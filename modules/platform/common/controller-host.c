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
 * See controller-host.h for setup order, teardown order, and locking rules.
 */

#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <stdalign.h>
#include <stdlib.h>
#include <string.h>

#include "controller-host.h"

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
    _In_ PlatformControllerHost_t*         host,
    _In_ PlatformControllerDevice_t*       device,
    _In_ enum PlatformControllerServeState serve)
{
    // Taking ServiceLock waits for any request that still runs.
    usched_mtx_lock(&host->ServiceLock);
    device->Serve = serve;
    usched_mtx_unlock(&host->ServiceLock);
}

static void
__AddDevice(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    usched_mtx_lock(&host->ServiceLock);
    list_append(&host->Devices, &device->Header);
    usched_mtx_unlock(&host->ServiceLock);
}

static void
__RemoveDevice(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    usched_mtx_lock(&host->ServiceLock);
    list_remove(&host->Devices, &device->Header);
    usched_mtx_unlock(&host->ServiceLock);
}

// host->Lock or host->ServiceLock must be held.
static PlatformControllerDevice_t*
__FindDevice(
    _In_ PlatformControllerHost_t* host,
    _In_ uuid_t                    deviceId)
{
    return list_find_value(&host->Devices, (void*)(uintptr_t)deviceId);
}

static oserr_t
__AcquireRanges(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    oserr_t oserr;

    if (host->Operations.SelectRanges == NULL) {
        return OS_EOK;
    }

    oserr = host->Operations.SelectRanges(device);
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
            ERROR("%s %u: acquiring register range %u failed: %u",
                  host->LogTag, device->DeviceId, device->RangesAcquired, oserr);
            return oserr;
        }
        device->RangesAcquired++;
    }
    return OS_EOK;
}

static oserr_t
__ReleaseRanges(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    oserr_t oserr;

    // Release in reverse order. On failure keep RangesAcquired so the next
    // teardown attempt starts at the range that failed.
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

static oserr_t
__StartDevice(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device,
    _In_ void*                       context)
{
    uuid_t  deviceId = device->DeviceId;
    oserr_t oserr;

    if (host->Operations.Describe != NULL) {
        oserr = host->Operations.Describe(device, context);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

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

    if (host->Operations.PostAcquire != NULL) {
        host->Operations.PostAcquire(device);
    }

    if (device->ProtocolCount > PLATFORM_CONTROLLER_MAX_PROTOCOLS) {
        ERROR("%s %u: device has %u protocols, maximum is %u",
              host->LogTag, deviceId, device->ProtocolCount, PLATFORM_CONTROLLER_MAX_PROTOCOLS);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < device->ProtocolCount; i++) {
        oserr = __RegisterProtocol(host, device->Protocols[i]);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    // Start serving before enabling the controller because deviced can send
    // requests before DeviceControllerEnable returns.
    __SetServe(host, device, PlatformControllerServeOn);

    if (device->ControllerKinds != 0) {
        oserr = DeviceControllerEnable(deviceId, device->ControllerKinds);
        if (oserr != OS_EOK) {
            ERROR("%s %u: enabling controller kinds 0x%x failed: %u",
                  host->LogTag, deviceId, device->ControllerKinds, oserr);
            return oserr;
        }
        device->Enabled = PlatformControllerEnableOn;
    }

    if (host->Operations.OnStarted != NULL) {
        host->Operations.OnStarted(device);
    }
    return OS_EOK;
}

static oserr_t
__StopDevice(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    uuid_t  deviceId = device->DeviceId;
    oserr_t oserr;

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

    __SetServe(host, device, PlatformControllerServeOff);

    if (host->Operations.Restore != NULL) {
        oserr = host->Operations.Restore(device);
        if (oserr != OS_EOK) {
            ERROR("%s %u: restoring device state failed: %u", host->LogTag, deviceId, oserr);
            return oserr;
        }
    }

    oserr = __ReleaseRanges(host, device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (device->Stage == PlatformControllerStagePrepared) {
        oserr = DeviceSetStage(deviceId, DeviceStop);
        if (oserr != OS_EOK) {
            ERROR("%s %u: stopping the device failed: %u", host->LogTag, deviceId, oserr);
            return oserr;
        }
        device->Stage = PlatformControllerStageNone;
    }
    return OS_EOK;
}

static oserr_t
__ReleaseDevice(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device)
{
    uuid_t  deviceId = device->DeviceId;
    oserr_t oserr;

    oserr = __StopDevice(host, device);
    if (oserr != OS_EOK) {
        WARNING("%s %u: teardown did not finish (%u), the device stays registered",
                host->LogTag, deviceId, oserr);
        return oserr;
    }

    __RemoveDevice(host, device);
    free(device);
    NOTICE("%s %u: device released", host->LogTag, deviceId);
    return OS_EOK;
}

void
PlatformControllerHostInitialize(
    _In_ PlatformControllerHost_t*             host,
    _In_ const char*                           logTag,
    _In_ size_t                                stateSize,
    _In_ uint32_t                              defaultControllerKinds,
    _In_ gracht_protocol_t*                    defaultProtocol,
    _In_ const PlatformControllerOperations_t* operations)
{
    memset(host, 0, sizeof(*host));
    host->LogTag = logTag;
    host->StateSize = stateSize;
    host->DefaultControllerKinds = defaultControllerKinds;
    host->DefaultProtocol = defaultProtocol;
    if (operations != NULL) {
        host->Operations = *operations;
    }
    list_construct(&host->Devices);
    usched_mtx_init(&host->Lock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&host->ServiceLock, USCHED_MUTEX_PLAIN);
}

oserr_t
PlatformControllerDeviceAddProtocol(
    _In_ PlatformControllerDevice_t* device,
    _In_ gracht_protocol_t*          protocol)
{
    if (protocol == NULL) {
        return OS_EOK;
    }

    if (device->ProtocolCount >= PLATFORM_CONTROLLER_MAX_PROTOCOLS) {
        ERROR("PlatformControllerDeviceAddProtocol: device %u exceeds %u protocols",
              device->DeviceId, PLATFORM_CONTROLLER_MAX_PROTOCOLS);
        return OS_ENOTSUPPORTED;
    }

    device->Protocols[device->ProtocolCount] = protocol;
    device->ProtocolCount++;
    return OS_EOK;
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
    _In_ PlatformControllerHost_t* host,
    _In_ uuid_t                    deviceId,
    _In_ void*                     context)
{
    PlatformControllerDevice_t* device;
    size_t                      allocSize;
    size_t                      headerSize = 0;
    oserr_t                     oserr;

    usched_mtx_lock(&host->Lock);
    if (__FindDevice(host, deviceId) != NULL) {
        WARNING("%s %u: device is already registered", host->LogTag, deviceId);
        usched_mtx_unlock(&host->Lock);
        return;
    }

    if (host->StateSize > 0) {
        headerSize = __DeviceHeaderSize();
        if (host->StateSize > SIZE_MAX - headerSize) {
            ERROR("%s %u: device state size overflows allocation", host->LogTag, deviceId);
            usched_mtx_unlock(&host->Lock);
            return;
        }
        allocSize = headerSize + host->StateSize;
    } else {
        allocSize = sizeof(PlatformControllerDevice_t);
    }

    device = calloc(1, allocSize);
    if (device == NULL) {
        ERROR("%s %u: allocating the device state failed", host->LogTag, deviceId);
        usched_mtx_unlock(&host->Lock);
        return;
    }

    ELEMENT_INIT(&device->Header, (void*)(uintptr_t)deviceId, device);
    device->DeviceId = deviceId;
    device->ControllerKinds = host->DefaultControllerKinds;
    if (host->DefaultProtocol != NULL) {
        device->Protocols[0] = host->DefaultProtocol;
        device->ProtocolCount = 1;
    }
    if (host->StateSize > 0) {
        device->State = (uint8_t*)device + headerSize;
    }
    __AddDevice(host, device);

    oserr = __StartDevice(host, device, context);
    if (oserr != OS_EOK) {
        ERROR("%s %u: setup failed: %u", host->LogTag, deviceId, oserr);
        oserr = __ReleaseDevice(host, device);
        if (oserr != OS_EOK) {
            ERROR("%s %u: rollback after failed setup did not finish: %u",
                  host->LogTag, deviceId, oserr);
        }
    }
    usched_mtx_unlock(&host->Lock);
}

oserr_t
PlatformControllerUnregister(
    _In_ PlatformControllerHost_t* host,
    _In_ uuid_t                    deviceId)
{
    PlatformControllerDevice_t* device;
    oserr_t                     oserr = OS_ENOENT;

    usched_mtx_lock(&host->Lock);
    device = __FindDevice(host, deviceId);
    if (device != NULL) {
        oserr = __ReleaseDevice(host, device);
    }
    usched_mtx_unlock(&host->Lock);
    return oserr;
}

void
PlatformControllerReleaseAll(
    _In_ PlatformControllerHost_t* host)
{
    element_t* element;
    element_t* next;

    // One attempt per device. Read element->next before releasing in case the
    // element is freed and unlinked.
    usched_mtx_lock(&host->Lock);
    for (element = host->Devices.head; element != NULL; element = next) {
        PlatformControllerDevice_t* device = element->value;
        oserr_t                     oserr;

        next = element->next;
        oserr = __ReleaseDevice(host, device);
        if (oserr != OS_EOK) {
            ERROR("%s %u: teardown did not finish (%u), the device keeps its resources",
                  host->LogTag, device->DeviceId, oserr);
        }
    }
    usched_mtx_unlock(&host->Lock);
}

PlatformControllerDevice_t*
PlatformControllerLockServing(
    _In_ PlatformControllerHost_t* host,
    _In_ uuid_t                    deviceId)
{
    PlatformControllerDevice_t* device;

    // Always acquire ServiceLock so callers pair every call with one unlock.
    usched_mtx_lock(&host->ServiceLock);
    device = __FindDevice(host, deviceId);
    if (device == NULL || device->Serve != PlatformControllerServeOn) {
        return NULL;
    }
    return device;
}

void
PlatformControllerUnlock(
    _In_ PlatformControllerHost_t* host)
{
    usched_mtx_unlock(&host->ServiceLock);
}
