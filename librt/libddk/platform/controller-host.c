/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Shared controller-device host for platform drivers.
 * See controller-host.h for the block types, the setup order, the teardown
 * order and the locking rules.
 */

#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <os/usched/cond.h>
#include <stdalign.h>
#include <stdlib.h>
#include <string.h>

#include <ddk/platform/controller-host.h>

extern gracht_server_t* __crt_get_module_server(void);

static size_t
__DeviceHeaderSize(void)
{
    size_t alignment = alignof(max_align_t);
    size_t size = sizeof(PlatformControllerDevice_t);

    return (size + alignment - 1U) & ~(alignment - 1U);
}

static void
__SetServe(
    _In_ PlatformControllerDevice_t*       device,
    _In_ enum PlatformControllerServeState serve)
{
    // Taking the device's ServeLock waits for a request of it that still
    // runs. Requests of other devices go on.
    usched_mtx_lock(&device->ServeLock);
    device->Serve = serve;
    usched_mtx_unlock(&device->ServeLock);
}

static void
__AddDevice(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    usched_mtx_lock(&host->ListLock);
    list_append(&host->Devices, &device->Header);
    usched_mtx_unlock(&host->ListLock);
}

// Unlinks a device, then waits until no request holds it any more, so the
// caller may free it. A request that found the device before it was
// unlinked counts in Users until it is done with the record (see
// PlatformControllerLockServing and PlatformControllerUnlock).
static void
__RemoveDevice(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    usched_mtx_lock(&host->ListLock);
    list_remove(&host->Devices, &device->Header);
    while (device->Users != 0) {
        usched_cnd_wait(&host->UsersDone, &host->ListLock);
    }
    usched_mtx_unlock(&host->ListLock);
}

// host->Lock or host->ListLock must be held.
static PlatformControllerDevice_t*
__FindDevice(
    _In_ PlatformControllerHost_t* host,
    _In_ uuid_t                    deviceId)
{
    return list_find_value(&host->Devices, (void*)(uintptr_t)deviceId);
}

static const char*
__KindName(
    _In_ uint32_t kind)
{
    switch (kind) {
        case DEVICE_CONTROLLER_GPIO:         return "GPIO controller";
        case DEVICE_CONTROLLER_CLOCK:        return "clock controller";
        case DEVICE_CONTROLLER_FIRMWARE:     return "firmware client";
        case DEVICE_CONTROLLER_I2C:          return "I2C controller";
        case DEVICE_CONTROLLER_PINS:         return "pin controller";
        case DEVICE_CONTROLLER_RESET:        return "reset controller";
        case DEVICE_CONTROLLER_POWER_DOMAIN: return "power domain controller";
        default:                             return "controller of an unknown kind";
    }
}

/////////////////////////////////////////////////////////////////////////////
// Block types.

// The key of a type for an identity: its Compatible or its AcpiId.
static const char*
__TypeKey(
    _In_ const PlatformControllerBlockType_t* type,
    _In_ enum PlatformControllerIdentity      identity)
{
    if (identity == PlatformControllerIdentityAcpi) {
        return type->AcpiId;
    }
    return type->Compatible;
}

// Finds the type by the identity list of the device's description. The first
// entry of the list that names a type decides, as deviced keeps the order of
// the firmware. The register ranges are not taken from the description: it
// carries only base and length, and the I/O handle that DeviceIoAcquire needs
// exists only once DeviceGetResources asked deviced for it. So each type's
// SelectRanges still reads them.
static oserr_t
__FindBlockType(
    _In_  PlatformControllerHost_t*             host,
    _In_  uuid_t                                deviceId,
    _In_  enum PlatformControllerIdentity       identity,
    _In_  const char*                           list,
    _In_  uint32_t                              length,
    _Out_ const PlatformControllerBlockType_t** typeOut)
{
    uint32_t offset = 0;

    if (list == NULL || length == 0 || list[length - 1] != '\0') {
        ERROR("%s %u: the description has no readable identity list", host->LogTag, deviceId);
        return OS_ENOTSUPPORTED;
    }

    while (offset < length) {
        const char* entry = list + offset;

        for (uint32_t i = 0; i < host->TypeCount; i++) {
            const char* key = __TypeKey(&host->Types[i], identity);

            if (key == NULL) {
                continue;
            }
            if (strcmp(entry, key) == 0) {
                *typeOut = &host->Types[i];
                return OS_EOK;
            }
        }
        offset += (uint32_t)strlen(entry) + 1;
    }

    ERROR("%s %u: the device is no %s block this driver knows (first identity %s)",
          host->LogTag, deviceId, host->LogTag, list);
    return OS_ENOTSUPPORTED;
}

// The controller kinds of a type, one for each contract table it sets.
static uint32_t
__TypeKinds(
    _In_ const PlatformControllerBlockType_t* type)
{
    uint32_t kinds = 0;

    if (type->Gpio != NULL) {
        kinds |= DEVICE_CONTROLLER_GPIO;
    }
    if (type->Clock != NULL) {
        kinds |= DEVICE_CONTROLLER_CLOCK;
    }
    if (type->Firmware != NULL) {
        kinds |= DEVICE_CONTROLLER_FIRMWARE;
    }
    if (type->Pins != NULL) {
        kinds |= DEVICE_CONTROLLER_PINS;
    }
    if (type->Reset != NULL) {
        kinds |= DEVICE_CONTROLLER_RESET;
    }
    if (type->PowerDomain != NULL) {
        kinds |= DEVICE_CONTROLLER_POWER_DOMAIN;
    }
    return kinds;
}

static oserr_t
__AllocateDevice(
    _In_  PlatformControllerHost_t*            host,
    _In_  uuid_t                               deviceId,
    _In_  const PlatformControllerBlockType_t* type,
    _Out_ PlatformControllerDevice_t**         deviceOut)
{
    PlatformControllerDevice_t* device;
    size_t                      allocSize = sizeof(PlatformControllerDevice_t);
    size_t                      headerSize = 0;

    if (type->StateSize > 0) {
        headerSize = __DeviceHeaderSize();
        if (type->StateSize > SIZE_MAX - headerSize) {
            ERROR("%s %u: device state size overflows allocation", host->LogTag, deviceId);
            return OS_EINVALPARAMS;
        }
        allocSize = headerSize + type->StateSize;
    }

    device = calloc(1, allocSize);
    if (device == NULL) {
        ERROR("%s %u: allocating the device state failed", host->LogTag, deviceId);
        return OS_EOOM;
    }

    ELEMENT_INIT(&device->Header, (void*)(uintptr_t)deviceId, device);
    usched_mtx_init(&device->ServeLock, USCHED_MUTEX_PLAIN);
    device->DeviceId = deviceId;
    device->Type = type;
    device->ControllerKinds = __TypeKinds(type);
    if (type->StateSize > 0) {
        device->State = (uint8_t*)device + headerSize;
    }
    *deviceOut = device;
    return OS_EOK;
}

static oserr_t
__Describe(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    oserr_t oserr;

    if (device->Type->Operations.Describe != NULL) {
        oserr = device->Type->Operations.Describe(device, context);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    // Teardown runs Restore only from here on, as Describe has filled the
    // state that Restore reads.
    device->Stage = PlatformControllerStageDescribed;
    return OS_EOK;
}

// Finds the type of the device, then lists a new record for it and runs
// Operations.Describe. deviceOut is NULL when no record was listed, and the
// record otherwise, also when Describe failed.
static oserr_t
__CreateDevice(
    _In_  PlatformControllerHost_t*       host,
    _In_  uuid_t                          deviceId,
    _In_  enum PlatformControllerIdentity identity,
    _In_  const char*                     ids,
    _In_  uint32_t                        idsLength,
    _In_  const void*                     context,
    _Out_ PlatformControllerDevice_t**    deviceOut)
{
    const PlatformControllerBlockType_t* type;
    PlatformControllerDevice_t*          device;
    oserr_t                              oserr;

    *deviceOut = NULL;
    oserr = __FindBlockType(host, deviceId, identity, ids, idsLength, &type);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __AllocateDevice(host, deviceId, type, &device);
    if (oserr != OS_EOK) {
        return oserr;
    }
    __AddDevice(host, device);
    *deviceOut = device;

    oserr = __Describe(device, context);
    if (oserr != OS_EOK) {
        ERROR("%s %u: the description of the %s block cannot be used: %u",
              host->LogTag, deviceId, __TypeKey(type, identity), oserr);
        return oserr;
    }
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Setup.

static oserr_t
__AcquireRanges(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    oserr_t oserr;

    if (device->Type->Operations.SelectRanges == NULL) {
        return OS_EOK;
    }

    oserr = device->Type->Operations.SelectRanges(device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (device->RangeCount > PLATFORM_CONTROLLER_MAX_RANGES) {
        ERROR("%s %u: driver selected %u register ranges, maximum is %u",
              host->LogTag, device->DeviceId, device->RangeCount, PLATFORM_CONTROLLER_MAX_RANGES);
        return OS_EINVALPARAMS;
    }

    while (device->RangesAcquired < device->RangeCount) {
        oserr = DeviceIoAcquire(&device->Ranges[device->RangesAcquired]);
        if (oserr != OS_EOK) {
            if (device->Type->RangeMode == PlatformControllerRangesOptional) {
                // The device serves with the ranges mapped so far. Teardown
                // releases only those.
                ERROR("%s %u: acquiring register range %u failed: %u, the device serves without it",
                      host->LogTag, device->DeviceId, device->RangesAcquired, oserr);
                device->RangeCount = device->RangesAcquired;
                return OS_EOK;
            }
            ERROR("%s %u: acquiring register range %u failed: %u",
                  host->LogTag, device->DeviceId, device->RangesAcquired, oserr);
            return oserr;
        }
        device->RangesAcquired++;
    }
    return OS_EOK;
}

static oserr_t
__StartDma(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    oserr_t oserr;

    // The DMA memory exists before DeviceStart, which lets the device reach
    // memory through its DMA description.
    if (device->Type->Operations.OpenDma != NULL) {
        oserr = device->Type->Operations.OpenDma(device);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    oserr = DeviceSetStage(device->DeviceId, DeviceStart);
    if (oserr != OS_EOK) {
        ERROR("%s %u: starting the device failed: %u", host->LogTag, device->DeviceId, oserr);
        return oserr;
    }
    device->Stage = PlatformControllerStageStarted;
    return OS_EOK;
}

static oserr_t
__RegisterProtocol(
    _In_ PlatformControllerHost_t* host,
    _In_ gracht_protocol_t*        protocol)
{
    int result;

    if (protocol == NULL) {
        return OS_EOK;
    }

    for (uint32_t i = 0; i < host->RegisteredProtocolCount; i++) {
        if (host->RegisteredProtocols[i] == protocol) {
            return OS_EOK;
        }
    }

    if (host->RegisteredProtocolCount >= PLATFORM_CONTROLLER_MAX_PROTOCOLS) {
        ERROR("%s: protocol table is full (%u entries)",
              host->LogTag, PLATFORM_CONTROLLER_MAX_PROTOCOLS);
        return OS_EUNKNOWN;
    }

    result = gracht_server_register_protocol(__crt_get_module_server(), protocol);
    if (result != 0) {
        ERROR("%s: registering controller protocol failed: %i", host->LogTag, result);
        return OS_EUNKNOWN;
    }

    host->RegisteredProtocols[host->RegisteredProtocolCount] = protocol;
    host->RegisteredProtocolCount++;
    return OS_EOK;
}

// Registers the protocol of each contract table of the type, in the order
// of the controller kind bits. A table without a protocol is refused, as its
// contract could not be served.
static oserr_t
__RegisterProtocols(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    const PlatformControllerBlockType_t* type = device->Type;
    struct {
        const void*        Table;
        gracht_protocol_t* Protocol;
        const char*        Name;
    } contracts[] = {
        { type->Gpio, type->Gpio != NULL ? type->Gpio->Protocol : NULL, "gpio" },
        { type->Clock, type->Clock != NULL ? type->Clock->Protocol : NULL, "clock" },
        { type->Firmware, type->Firmware != NULL ? type->Firmware->Protocol : NULL, "firmware" },
        { type->Pins, type->Pins != NULL ? type->Pins->Protocol : NULL, "pins" },
        { type->Reset, type->Reset != NULL ? type->Reset->Protocol : NULL, "reset" },
        { type->PowerDomain, type->PowerDomain != NULL ? type->PowerDomain->Protocol : NULL, "power_domain" }
    };
    oserr_t oserr;

    for (uint32_t i = 0; i < sizeof(contracts) / sizeof(contracts[0]); i++) {
        if (contracts[i].Table == NULL) {
            continue;
        }
        if (contracts[i].Protocol == NULL) {
            ERROR("%s %u: the %s table of the block type names no protocol",
                  host->LogTag, device->DeviceId, contracts[i].Name);
            return OS_EINVALPARAMS;
        }

        oserr = __RegisterProtocol(host, contracts[i].Protocol);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}

// deviced has nothing behind at least one kind of the set. A refused enable
// changes nothing, so each kind is tried on its own, from the lowest bit up.
// ControllerKinds ends up as the kinds deviced accepted, which is what
// teardown disables.
static oserr_t
__EnableEachKind(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    uint32_t wanted = device->ControllerKinds;
    uint32_t accepted = 0;
    oserr_t  oserr = OS_EOK;

    for (uint32_t kind = 1; kind != 0 && kind <= wanted; kind <<= 1) {
        if ((wanted & kind) == 0) {
            continue;
        }

        oserr = DeviceControllerEnable(device->DeviceId, kind);
        if (oserr == OS_ENOENT) {
            NOTICE("%s %u: deviced has no %s behind this device", host->LogTag, device->DeviceId, __KindName(kind));
            oserr = OS_EOK;
            continue;
        }
        if (oserr != OS_EOK) {
            ERROR("%s %u: enabling the %s kind failed: %u",
                  host->LogTag, device->DeviceId, __KindName(kind), oserr);
            break;
        }
        accepted |= kind;
    }

    device->ControllerKinds = accepted;
    if (accepted != 0) {
        device->Enabled = PlatformControllerEnableOn;
    }
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (accepted == 0) {
        ERROR("%s %u: deviced has no controller of kinds 0x%x behind this device",
              host->LogTag, device->DeviceId, wanted);
        return OS_ENOENT;
    }
    return OS_EOK;
}

static oserr_t
__EnableController(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    oserr_t oserr;

    oserr = DeviceControllerEnable(device->DeviceId, device->ControllerKinds);
    if (oserr == OS_EOK) {
        device->Enabled = PlatformControllerEnableOn;
        return OS_EOK;
    }

    if (oserr == OS_ENOENT && device->Type->EnableMode == PlatformControllerEnableEachKind) {
        return __EnableEachKind(host, device);
    }

    ERROR("%s %u: enabling controller kinds 0x%x failed: %u",
          host->LogTag, device->DeviceId, device->ControllerKinds, oserr);
    return oserr;
}

// Runs the setup of a described device, from DevicePrepare on.
static oserr_t
__StartDevice(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    const PlatformControllerBlockType_t* type = device->Type;
    uuid_t                               deviceId = device->DeviceId;
    oserr_t                              oserr;

    oserr = DeviceSetStage(deviceId, DevicePrepare);
    if (oserr != OS_EOK) {
        ERROR("%s %u: preparing the device failed: %u", host->LogTag, deviceId, oserr);
        return oserr;
    }
    device->Stage = PlatformControllerStagePrepared;

    oserr = __AcquireRanges(host, device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (type->StartMode == PlatformControllerStartDma) {
        oserr = __StartDma(host, device);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    if (type->Operations.Check != NULL) {
        oserr = type->Operations.Check(device);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    oserr = __RegisterProtocols(host, device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Start serving before enabling the controller because deviced can send
    // requests before DeviceControllerEnable returns.
    __SetServe(device, PlatformControllerServeOn);

    if (device->ControllerKinds != 0) {
        oserr = __EnableController(host, device);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    if (type->Operations.OnStarted != NULL) {
        type->Operations.OnStarted(device);
    }
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Teardown.

static oserr_t
__ReleaseRanges(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    oserr_t oserr;

    // Release in reverse order. On failure keep RangesAcquired, so the record
    // still names the ranges that stay mapped.
    while (device->RangesAcquired != 0) {
        oserr = DeviceIoRelease(&device->Ranges[device->RangesAcquired - 1]);
        if (oserr != OS_EOK) {
            ERROR("%s %u: releasing register range %u failed: %u",
                  host->LogTag, device->DeviceId, device->RangesAcquired - 1, oserr);
            return oserr;
        }
        device->RangesAcquired--;
    }
    return OS_EOK;
}

static oserr_t
__CanStop(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    oserr_t oserr;

    if (device->Type->Operations.CanStop == NULL) {
        return OS_EOK;
    }

    // The hook reads state that requests of the device change, so none of
    // them may run while it decides.
    usched_mtx_lock(&device->ServeLock);
    oserr = device->Type->Operations.CanStop(device);
    usched_mtx_unlock(&device->ServeLock);
    if (oserr != OS_EOK) {
        WARNING("%s %u: the device refuses to stop (%u), it keeps serving", host->LogTag, device->DeviceId, oserr);
        return oserr;
    }
    return OS_EOK;
}

static oserr_t
__StopDevice(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    const PlatformControllerBlockType_t* type = device->Type;
    uuid_t                               deviceId = device->DeviceId;
    oserr_t                              oserr;

    oserr = __CanStop(host, device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // deviced must stop sending requests before the device stops serving.
    if (device->Enabled == PlatformControllerEnableOn) {
        oserr = DeviceControllerDisable(deviceId, device->ControllerKinds);
        if (oserr != OS_EOK && oserr != OS_ENOENT) {
            WARNING("%s %u: disabling controller kinds 0x%x failed: %u, keeping device serving",
                    host->LogTag, deviceId, device->ControllerKinds, oserr);
            return oserr;
        }
        device->Enabled = PlatformControllerEnableOff;
    }

    __SetServe(device, PlatformControllerServeOff);

    if (device->Stage >= PlatformControllerStageDescribed && type->Operations.Restore != NULL) {
        oserr = type->Operations.Restore(device);
        if (oserr != OS_EOK) {
            ERROR("%s %u: restoring device state failed: %u", host->LogTag, deviceId, oserr);
            return oserr;
        }
    }

    if (device->Stage >= PlatformControllerStagePrepared && type->StartMode == PlatformControllerStartDma &&
        type->Operations.CloseDma != NULL) {
        oserr = type->Operations.CloseDma(device);
        if (oserr != OS_EOK) {
            ERROR("%s %u: freeing the DMA memory failed: %u", host->LogTag, deviceId, oserr);
            return oserr;
        }
    }

    oserr = __ReleaseRanges(host, device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // DeviceStop also undoes a DevicePrepare that was never followed by a
    // successful DeviceStart.
    if (device->Stage >= PlatformControllerStagePrepared) {
        oserr = DeviceSetStage(deviceId, DeviceStop);
        if (oserr != OS_EOK) {
            ERROR("%s %u: stopping the device failed: %u", host->LogTag, deviceId, oserr);
            return oserr;
        }
        device->Stage = PlatformControllerStageDescribed;
    }
    return OS_EOK;
}

// Tears a device down and frees its record. A teardown that does not finish
// keeps the record listed with what was not released: a device whose
// controller is still enabled must keep answering deviced, and the record
// names the ranges and the stage that stay.
static oserr_t
__ReleaseDevice(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    uuid_t  deviceId = device->DeviceId;
    oserr_t oserr;

    oserr = __StopDevice(host, device);
    if (oserr != OS_EOK) {
        WARNING("%s %u: teardown did not finish (%u), the device keeps what was not released",
                host->LogTag, deviceId, oserr);
        return oserr;
    }

    __RemoveDevice(host, device);
    free(device);
    NOTICE("%s %u: device released", host->LogTag, deviceId);
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Entry points.

void
PlatformControllerHostInitialize(
    _In_ PlatformControllerHost_t*            host,
    _In_ const char*                          logTag,
    _In_ const PlatformControllerBlockType_t* types,
    _In_ uint32_t                             typeCount)
{
    memset(host, 0, sizeof(*host));
    host->LogTag = logTag;
    host->Types = types;
    host->TypeCount = typeCount;
    list_construct(&host->Devices);
    usched_mtx_init(&host->Lock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&host->ListLock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&host->UsersDone);
}

oserr_t
PlatformControllerRegisterDriverProtocol(
    _In_ const char*        logTag,
    _In_ gracht_protocol_t* protocol)
{
    int result;

    result = gracht_server_register_protocol(__crt_get_module_server(), protocol);
    if (result != 0) {
        ERROR("%s: registering the driver protocol failed: %i", logTag, result);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

void
PlatformControllerRegister(
    _In_ PlatformControllerHost_t*       host,
    _In_ uuid_t                          deviceId,
    _In_ enum PlatformControllerIdentity identity,
    _In_ const char*                     ids,
    _In_ uint32_t                        idsLength,
    _In_ const void*                     context)
{
    PlatformControllerDevice_t* device;
    oserr_t                     oserr;

    usched_mtx_lock(&host->Lock);
    if (__FindDevice(host, deviceId) != NULL) {
        WARNING("%s %u: device is already registered", host->LogTag, deviceId);
        usched_mtx_unlock(&host->Lock);
        return;
    }

    oserr = __CreateDevice(host, deviceId, identity, ids, idsLength, context, &device);
    if (oserr == OS_EOK) {
        oserr = __StartDevice(host, device);
    }

    if (oserr != OS_EOK) {
        ERROR("%s %u: setup failed: %u", host->LogTag, deviceId, oserr);
        // __ReleaseDevice logs a teardown that does not finish.
        if (device != NULL) {
            (void)__ReleaseDevice(host, device);
        }
    }
    usched_mtx_unlock(&host->Lock);
}

void
PlatformControllerReleaseAll(
    _In_ PlatformControllerHost_t* host)
{
    element_t* element;
    element_t* next;

    // One attempt per device. __ReleaseDevice logs a teardown that does not
    // finish. Read element->next first, as a released device is unlinked and
    // freed.
    usched_mtx_lock(&host->Lock);
    for (element = host->Devices.head; element != NULL; element = next) {
        next = element->next;
        (void)__ReleaseDevice(host, element->value);
    }
    usched_mtx_unlock(&host->Lock);
}

PlatformControllerDevice_t*
PlatformControllerLockServing(
    _In_ PlatformControllerHost_t* host,
    _In_ uuid_t                    deviceId)
{
    PlatformControllerDevice_t* device;

    // Users keeps the record alive while the list lock is not held. The
    // list lock is let go before the device's ServeLock is taken, so a
    // request that waits for its device never holds up the lookups of the
    // others.
    usched_mtx_lock(&host->ListLock);
    device = __FindDevice(host, deviceId);
    if (device != NULL) {
        device->Users++;
    }
    usched_mtx_unlock(&host->ListLock);
    if (device == NULL) {
        return NULL;
    }

    usched_mtx_lock(&device->ServeLock);
    if (device->Serve != PlatformControllerServeOn) {
        PlatformControllerUnlock(host, device);
        return NULL;
    }
    return device;
}

void
PlatformControllerUnlock(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    if (device == NULL) {
        return;
    }

    usched_mtx_unlock(&device->ServeLock);

    // The last request of a device that is being removed lets the removal
    // go on.
    usched_mtx_lock(&host->ListLock);
    device->Users--;
    if (device->Users == 0) {
        usched_cnd_notify_all(&host->UsersDone);
    }
    usched_mtx_unlock(&host->ListLock);
}
