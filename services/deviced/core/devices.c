/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 *
 * Device Manager
 * - Implementation of the device manager in the operating system.
 *   Keeps track of devices, their loaded drivers and bus management.
 */

//#define __TRACE
//#define __OSCONFIG_NODRIVERS

#include <assert.h>
#include <limits.h>
#include <devices.h>
#include <ddk/devices/acpi.h>
#include <ddk/devices/bus.h>
#include <ddk/devices/resources.h>
#include <ddk/convert/device.h>
#include <os/syslog.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/device.h>
#include <time-point.h>

#include "device-private.h"
#include "dma-private.h"
#include "drivers-private.h"

#include <sys_device_service_server.h>
#include <ctt_driver_service_client.h>

extern gracht_server_t* __crt_get_service_server(void);

struct __DmDeviceProtocol {
    element_t Header;
    char*     Name;
};

// How long the cleanup after a driver's exit waits for the requests of the
// driver to return, and for its DMA lease to be released, and how often it
// looks again. The idle event of a DMA binding is read within a second.
#define __DRIVER_LOST_WAIT_MS  30000U
#define __DRIVER_LOST_POLL_MS  50U

struct usched_mtx g_dmDevicesLock;
static list_t g_devices = LIST_INIT;

// The ID of the next device. An ID is never given out twice, as clients keep the
// ID of a device that is gone. After the last one this is UUID_INVALID, and no
// device can be added any more.
static uuid_t g_nextDeviceId = 1;

void
DmDevicesInitialize(void)
{
    TRACE("DmDevicesInitialize()");
    usched_mtx_init(&g_dmDevicesLock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_dmDmaLock, USCHED_MUTEX_PLAIN);
}

// Requires g_dmDevicesLock. The returned entry stays valid while that lock
// is held or while an active request or DMA lease keeps it from being freed.
DmDevice_t*
DmDeviceFindLocked(
    _In_ uuid_t deviceId)
{
    DmDevice_t* result = NULL;
    DmDevice_t* device;

    foreach (i, &g_devices) {
        device = i->value;
        if (device->Device->Id == deviceId) {
            result = device;
            break;
        }
    }
    return result;
}

void
DmDevicesDriverLinks(
    _In_ DmDriverLinkFn link,
    _In_ void*          context)
{
    DmDevice_t* device;
    DmDevice_t* parent;
    uuid_t      parentId;
    size_t      steps;
    size_t      limit;

    usched_mtx_lock(&g_dmDevicesLock);

    // A parent is registered before its children, so a parent chain never
    // loops. The walk is still bounded by the number of devices, so a broken
    // registry cannot keep it going.
    limit = (size_t)list_count(&g_devices);
    foreach (i, &g_devices) {
        device = i->value;
        if (device->DriverId == UUID_INVALID) {
            continue;
        }

        parentId = device->Device->ParentId;
        for (steps = 0; parentId != UUID_INVALID && steps < limit; steps++) {
            parent = DmDeviceFindLocked(parentId);
            if (parent == NULL) {
                break;
            }

            if (parent->DriverId != UUID_INVALID && parent->DriverId != device->DriverId) {
                link(context, device->DriverId, parent->DriverId);
            }
            parentId = parent->Device->ParentId;
        }
    }
    usched_mtx_unlock(&g_dmDevicesLock);
}

// The protocol kind of a registered description. The registry keeps the kind
// of each description, so the variant sent to a driver never depends on the
// description's size.
static enum DeviceDescriptionKind
__DescriptionKind(
    _In_ DmDeviceDescriptionKind_t kind)
{
    switch (kind) {
        case DmDeviceDescriptionGeneric:  return DeviceDescriptionBase;
        case DmDeviceDescriptionBus:      return DeviceDescriptionBus;
        case DmDeviceDescriptionUsb:      return DeviceDescriptionUsb;
        case DmDeviceDescriptionPlatform: return DeviceDescriptionPlatform;
        case DmDeviceDescriptionAcpi:     return DeviceDescriptionAcpi;
    }
    // __ValidDeviceRegistration refuses other kinds, so this is not reached.
    // The base kind fails the length check of to_sys_device_kind for every
    // larger description.
    return DeviceDescriptionBase;
}

oserr_t
DmDevicesRegister(
    _In_ uint64_t principal,
    _In_ uuid_t   driverHandle,
    _In_ uuid_t   deviceId)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driverHandle);
    DmDevice_t*              device;
    struct sys_device        protoDevice;
    oserr_t                  status;
    int                      sent;
    TRACE("DmDevicesRegister(driver=%u, device=%u)", driverHandle, deviceId);

    usched_mtx_lock(&g_dmDmaLock);
    status = DmDmaCheckAssignmentLocked(deviceId, principal);
    if (status != OS_EOK) {
        WARNING("DmDevicesRegister: device %u assignment rejected: %u", deviceId, status);
        usched_mtx_unlock(&g_dmDmaLock);
        return status;
    }

    // Copy the description under the registry lock. The message to the driver is
    // sent after the lock is released, so it must use its own copy.
    usched_mtx_lock(&g_dmDevicesLock);

    device = DmDeviceFindLocked(deviceId);
    if (device == NULL || device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded ||
        !(device->Flags & DEVICE_REGISTER_FLAG_LOADDRIVER)) {
        TRACE("DmDevicesRegister: device %u is not available for binding", deviceId);
        usched_mtx_unlock(&g_dmDevicesLock);
        usched_mtx_unlock(&g_dmDmaLock);
        return OS_ENOENT;
    }

    if (device->DriverId != UUID_INVALID) {
        TRACE("DmDevicesRegister: device %u already has driver %u", deviceId, device->DriverId);
        usched_mtx_unlock(&g_dmDevicesLock);
        usched_mtx_unlock(&g_dmDmaLock);
        return OS_EEXISTS;
    }

    status = to_sys_device_kind(device->Device, __DescriptionKind(device->Kind), &protoDevice);
    if (status != OS_EOK) {
        ERROR("DmDevicesRegister: failed to serialize device %u (kind %i) for driver %u: %u",
              deviceId, device->Kind, driverHandle, status);
        device->State = DmDeviceNoDriver;
        usched_mtx_unlock(&g_dmDevicesLock);
        usched_mtx_unlock(&g_dmDmaLock);
        return status;
    }

    // Publish both fields before sending: the driver may immediately use the
    // device after receiving its registration message.
    device->DriverId = driverHandle;
    device->DriverPrincipal = principal;
    usched_mtx_unlock(&g_dmDevicesLock);
    usched_mtx_unlock(&g_dmDmaLock);

    sent = ctt_driver_register_device(GetGrachtClient(), &msg.base, &protoDevice);
    if (sent != 0) {
        WARNING("DmDevicesRegister: sending device %u to driver %u failed: %i",
                deviceId, driverHandle, sent);
        sys_device_destroy(&protoDevice);
        // The driver may have received the device even though the send reported
        // a failure. Keep the assignment, and do not hand the device to a
        // different driver automatically.
        return OS_EUNKNOWN;
    }

    // Query supported protocols after registration. A failed query does not
    // undo the driver's registration.
    sent = ctt_driver_get_device_protocols(GetGrachtClient(), &msg.base, deviceId);
    if (sent != 0) {
        WARNING("DmDevicesRegister: protocol query for device %u, driver %u failed: %i",
                deviceId, driverHandle, sent);
    }
    sys_device_destroy(&protoDevice);
    TRACE("DmDevicesRegister: device %u sent to driver %u", deviceId, driverHandle);
    return OS_EOK;
}

oserr_t
DmDeviceGetDriver(
    _In_  uuid_t   deviceId,
    _In_  uint64_t principal,
    _Out_ uuid_t*  driverHandle)
{
    DmDevice_t* device;
    oserr_t     status = OS_EOK;

    usched_mtx_lock(&g_dmDevicesLock);
    device = DmDeviceFindLocked(deviceId);
    if (device == NULL || device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded) {
        status = OS_ENOENT;
    } else if (principal == 0 || device->DriverId == UUID_INVALID ||
               device->DriverPrincipal != principal) {
        status = OS_EPERMISSIONS;
    } else {
        *driverHandle = device->DriverId;
    }
    usched_mtx_unlock(&g_dmDevicesLock);
    return status;
}

oserr_t
DmDeviceCheckDriver(
    _In_ uuid_t   deviceId,
    _In_ uint64_t principal)
{
    DmDevice_t* device;
    oserr_t     status = OS_EOK;

    // The full 64-bit principal is compared. A caller whose low 32 bits match
    // the driver is still another process.
    usched_mtx_lock(&g_dmDevicesLock);
    device = DmDeviceFindLocked(deviceId);
    if (device == NULL) {
        status = OS_ENOENT;
    } else if (device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded) {
        status = OS_EBUSY;
    } else if (principal == 0 || device->DriverId == UUID_INVALID || device->DriverPrincipal != principal) {
        status = OS_EPERMISSIONS;
    }
    usched_mtx_unlock(&g_dmDevicesLock);
    return status;
}

void
DmHandleGetDevicesByProtocol(
    _In_ struct gracht_message* message,
    _In_ uint16_t               protocolID)
{
    int status;
    TRACE("DmHandleGetDevicesByProtocol(protocol=%u)", protocolID);

    usched_mtx_lock(&g_dmDevicesLock);
    foreach (node, &g_devices) {
        DmDevice_t* device = node->value;

        if (device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded) {
            continue;
        }

        foreach (protoNode, &device->Protocols) {
            struct __DmDeviceProtocol* protocol = protoNode->value;
            uint16_t                   id = (uint16_t)(uintptr_t)protocol->Header.key;

            if (id == protocolID) {
                status = sys_device_event_protocol_device_single(
                    __crt_get_service_server(),
                    message->client,
                    device->Device->Id,
                    device->DriverId,
                    protocolID
                );
                if (status != 0) {
                    WARNING("DmHandleGetDevicesByProtocol: sending device %u for protocol %u failed: %i",
                            device->Device->Id, protocolID, status);
                }
            }
        }
    }

    usched_mtx_unlock(&g_dmDevicesLock);
}

// On success, the caller must later drop this request with
// DmDeviceRequestRelease (or swap it for a DMA lease). Incrementing
// ActiveRequests keeps the device entry alive once g_dmDevicesLock is released.
oserr_t
DmDeviceRequestAcquire(
    _In_  uuid_t       deviceId,
    _Out_ DmDevice_t** deviceOut)
{
    DmDevice_t* device;

    usched_mtx_lock(&g_dmDevicesLock);

    device = DmDeviceFindLocked(deviceId);
    if (device == NULL) {
        TRACE("DmDeviceRequestAcquire: device %u was not found", deviceId);
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_ENOENT;
    }

    if (device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded) {
        TRACE("DmDeviceRequestAcquire: device %u is being removed or its driver has ended", deviceId);
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_EBUSY;
    }

    // Stop before ActiveRequests wraps back to zero, which would let removal
    // free the device while a callback is still running.
    if (device->ActiveRequests == UINT_MAX) {
        WARNING("DmDeviceRequestAcquire: active request count overflow for device %u", deviceId);
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_EOVERFLOW;
    }
    device->ActiveRequests++;

    *deviceOut = device;
    usched_mtx_unlock(&g_dmDevicesLock);
    return OS_EOK;
}

void
DmDeviceRequestRelease(
    _In_ DmDevice_t* device)
{
    usched_mtx_lock(&g_dmDevicesLock);
    device->ActiveRequests--;
    usched_mtx_unlock(&g_dmDevicesLock);
}

// Tells whether a request turns DMA on. Bus control with bus mastering set and
// the DeviceStart stage let the device reach memory, so only these two need a
// live DMA binding. Fails with OS_EINVALPARAMS when the buffer of one of the
// two has the wrong size. Every other request is answered with false.
static oserr_t
__RequestTurnsDmaOn(
    _In_  enum OSIOCtlRequest request,
    _In_  const void*         buffer,
    _In_  size_t              length,
    _Out_ bool*               turnsDmaOnOut)
{
    *turnsDmaOnOut = false;
    if (request == OSIOCTLREQUEST_BUS_CONTROL) {
        if (buffer == NULL || length < sizeof(struct OSIOCtlBusControl)) {
            return OS_EINVALPARAMS;
        }
        *turnsDmaOnOut = (((const struct OSIOCtlBusControl*)buffer)->Flags &
                          DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE) != 0;
    } else if (request == OSIOCTLREQUEST_DEVICE_SET_STAGE) {
        if (buffer == NULL || length != sizeof(enum DeviceStage)) {
            return OS_EINVALPARAMS;
        }
        *turnsDmaOnOut = *(const enum DeviceStage*)buffer == DeviceStart;
    }
    return OS_EOK;
}

// Runs a request on the bus of the device. The device is kept alive with a
// request count instead of the registry lock, because that lock must not be
// held during a syscall or a bus callback.
static oserr_t
__RunBusControl(
    _In_    uint64_t            principal,
    _In_    uuid_t              deviceId,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    DmDevice_t*                    device;
    const DmDeviceBusOperations_t* operations;
    oserr_t                        status;

    status = DmDeviceRequestAcquire(deviceId, &device);
    if (status != OS_EOK) {
        return status;
    }

    operations = device->Bus.Operations;
    if (operations != NULL && operations->Control != NULL) {
        status = operations->Control(device->Bus.Context, (uuid_t)principal, request, buffer, length);
    } else {
        status = OS_ENOTSUPPORTED;
    }
    DmDeviceRequestRelease(device);
    return status;
}

// Runs a request that turns DMA on. The binding check and the hardware write
// both run under the DMA lock, so DMA recovery cannot stop the host or retire
// the binding in between. The lock stays held while the bus runs the request.
static oserr_t
__RunDmaBusControl(
    _In_    uint64_t            principal,
    _In_    uuid_t              deviceId,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    oserr_t status;

    usched_mtx_lock(&g_dmDmaLock);

    // Read the pending kernel events first, so an idle binding is retired
    // before it is checked. A failed read is only logged here: a lost DMA
    // manager makes the binding check below refuse the request.
    status = DmDmaDrainEventsLocked();
    if (status != OS_EOK) {
        WARNING("__RunDmaBusControl: device %u event drain failed: %u", deviceId, status);
    }

    // Checks the driver again, now under the DMA lock, and then its binding.
    status = DmDmaCheckControlLocked(deviceId, principal);
    if (status != OS_EOK) {
        usched_mtx_unlock(&g_dmDmaLock);
        return status;
    }

    status = __RunBusControl(principal, deviceId, request, buffer, length);
    usched_mtx_unlock(&g_dmDmaLock);
    return status;
}

oserr_t
DmHandleIoctl(
    _In_    uint64_t            principal,
    _In_    uuid_t              deviceId,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    oserr_t status;
    bool    turnsDmaOn;

    // Only the driver of the device may send it requests. The driver of a
    // device is set once, and cleared only by DmDeviceDriverLost and by the
    // removal of the device. Both first turn new requests away
    // (DmDeviceDriverEnded, DmDeviceRemoving), then wait for every counted
    // request. So a request that passed this check either takes
    // its request count before the cleanup starts, and the cleanup waits for
    // its bus callback, or is refused when it takes the count. Removal is
    // checked again at the same point.
    status = DmDeviceCheckDriver(deviceId, principal);
    if (status != OS_EOK) {
        goto done;
    }

    if (principal > UINT32_MAX) {
        status = OS_EOVERFLOW;
        goto done;
    }

    status = __RequestTurnsDmaOn(request, buffer, length, &turnsDmaOn);
    if (status != OS_EOK) {
        goto done;
    }

    // A request that turns DMA on runs under the DMA lock. Every other request
    // runs without it, so a bus that waits for a controller driver only holds
    // up requests that need the same bus or dependency locks. Such a request
    // reads nothing that DMA recovery changes: recovery changes the DMA records
    // of deviced, and the bus state it touches is guarded by the bus's own lock.
    if (turnsDmaOn) {
        status = __RunDmaBusControl(principal, deviceId, request, buffer, length);
    } else {
        status = __RunBusControl(principal, deviceId, request, buffer, length);
    }

done:
    // OS_ENOENT (nothing of that kind, such as a device without GPIO lines)
    // is an answer the caller handles. Every other failure is a warning.
    if (status == OS_ENOENT) {
        TRACE("DmHandleIoctl: device %u caller %llu request 0x%x answered %u",
              deviceId, (unsigned long long)principal, request, status);
    } else if (status != OS_EOK) {
        WARNING("DmHandleIoctl: device %u caller %llu request 0x%x failed: %u",
                deviceId, (unsigned long long)principal, request, status);
    }
    return status;
}

oserr_t
DmHandleIoctl2(
    _In_  uint64_t     principal,
    _In_  uuid_t       deviceId,
    _In_  int          direction,
    _In_  unsigned int command,
    _In_  size_t       value,
    _In_  unsigned int width,
    _Out_ size_t*      valueOut)
{
    DmDevice_t*                    device;
    const DmDeviceBusOperations_t* operations;
    oserr_t                        status;

    if (valueOut == NULL) {
        return OS_EINVALPARAMS;
    }

    *valueOut = value;

    // Register access runs without the DMA lock, because it cannot turn DMA
    // on. Only the PCI bus offers it, and that bus refuses every raw write
    // below offset 0x40, where the command register with the bus master bit
    // lives. Bus mastering is turned on only by bus control or the DeviceStart
    // stage, which DmHandleIoctl runs under the DMA lock.
    status = DmDeviceCheckDriver(deviceId, principal);
    if (status != OS_EOK) {
        goto done;
    }

    if (principal > UINT32_MAX) {
        status = OS_EOVERFLOW;
        goto done;
    }

    status = DmDeviceRequestAcquire(deviceId, &device);
    if (status != OS_EOK) {
        goto done;
    }

    operations = device->Bus.Operations;

    if (operations == NULL || operations->AccessRegister == NULL) {
        status = OS_ENOTSUPPORTED;
    } else {
        status = operations->AccessRegister(
            device->Bus.Context,
            direction,
            command,
            valueOut,
            width
        );
    }
    DmDeviceRequestRelease(device);

done:
    if (status != OS_EOK) {
        WARNING("DmHandleIoctl2: device %u caller %llu register 0x%x failed: %u",
                deviceId, (unsigned long long)principal, command, status);
    }
    return status;
}

// Requires g_dmDevicesLock and a device that is still accepting protocols.
static oserr_t
__AddProtocolToDevice(
    _In_ const char*        protocolName,
    _In_ uint16_t           protocolID,
    _In_ DmDevice_t* device)
{
    struct __DmDeviceProtocol* protocol;

    // Protocol IDs must be unique within a device.
    foreach (node, &device->Protocols) {
        protocol = node->value;
        if ((uint16_t)(uintptr_t)protocol->Header.key == protocolID) {
            return OS_EEXISTS;
        }
    }

    protocol = malloc(sizeof(*protocol));
    if (protocol == NULL) {
        ERROR("__AddProtocolToDevice: failed to allocate protocol %u for device %u",
              protocolID, device->Device->Id);
        return OS_EOOM;
    }

    protocol->Name = strdup(protocolName);
    if (protocol->Name == NULL) {
        ERROR("__AddProtocolToDevice: failed to copy protocol %u name for device %u",
              protocolID, device->Device->Id);
        free(protocol);
        return OS_EOOM;
    }

    ELEMENT_INIT(&protocol->Header, (uintptr_t)protocolID, protocol);
    list_append(&device->Protocols, &protocol->Header);
    return OS_EOK;
}

void
DmHandleRegisterProtocol(
    _In_ uuid_t      deviceID,
    _In_ const char* protocolName,
    _In_ uint16_t    protocolID)
{
    DmDevice_t* device;
    oserr_t            oserr;
    int                status;
    TRACE("DmHandleRegisterProtocol(device=%u, protocol=%u, name=%s)",
          deviceID, protocolID, protocolName);

    usched_mtx_lock(&g_dmDevicesLock);

    device = DmDeviceFindLocked(deviceID);
    if (device == NULL || device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded ||
        device->DriverId == UUID_INVALID) {
        TRACE("DmHandleRegisterProtocol: device %u has no active driver", deviceID);
        usched_mtx_unlock(&g_dmDevicesLock);
        return;
    }

    oserr = __AddProtocolToDevice(protocolName, protocolID, device);
    if (oserr != OS_EOK) {
        if (oserr == OS_EEXISTS) {
            TRACE("DmHandleRegisterProtocol: device %u already has protocol %u", deviceID, protocolID);
        } else {
            WARNING("DmHandleRegisterProtocol: adding protocol %u to device %u failed: %u",
                    protocolID, deviceID, oserr);
        }
        usched_mtx_unlock(&g_dmDevicesLock);
        return;
    }

    // Subscribers may have queried before this driver finished attaching.
    status = sys_device_event_protocol_device_all(
        __crt_get_service_server(),
        deviceID,
        device->DriverId,
        protocolID
    );
    if (status != 0) {
        WARNING("DmHandleRegisterProtocol: broadcasting device %u protocol %u failed: %i",
                deviceID, protocolID, status);
    }
    usched_mtx_unlock(&g_dmDevicesLock);
}

static void
__TryLocateDriver(
    _In_ uuid_t deviceId)
{
    DmDevice_t*                 device;
    struct DriverIdentification identification = { 0 };
    PlatformDevice_t*           platform;
    AcpiDevice_t*               acpi;
    char                        compatibles[PLATFORM_DEVICE_MAX_COMPATIBLES];
    char                        acpiIds[ACPI_DEVICE_MAX_IDS];
    oserr_t                     status;
    TRACE("__TryLocateDriver(device=%u)", deviceId);

    usched_mtx_lock(&g_dmDevicesLock);
    device = DmDeviceFindLocked(deviceId);
    if (device == NULL || device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded) {
        usched_mtx_unlock(&g_dmDevicesLock);
        return;
    }
    if (device->State == DmDeviceDriverRequested || !(device->Flags & DEVICE_REGISTER_FLAG_LOADDRIVER)) {
        usched_mtx_unlock(&g_dmDevicesLock);
        return;
    }

    // The kernel drives an ACPI device with this flag, so no driver may get
    // it, even when binding was enabled for it (D26).
    if (device->Kind == DmDeviceDescriptionAcpi &&
        (((AcpiDevice_t*)device->Device)->Flags & ACPI_DEVICE_KERNEL_MANAGED)) {
        usched_mtx_unlock(&g_dmDevicesLock);
        return;
    }

    identification.VendorId = device->Device->VendorId;
    identification.ProductId = device->Device->ProductId;
    identification.Class = device->Device->Class;
    identification.Subclass = device->Device->Subclass;

    // The names are copied, as the lock is released before the lookup. The
    // registry checked both lengths against their arrays at registration.
    if (device->Kind == DmDeviceDescriptionPlatform) {
        platform = (PlatformDevice_t*)device->Device;
        memcpy(compatibles, platform->Compatibles, platform->CompatibleLength);
        identification.Kind = DriverIdentityPlatform;
        identification.FirmwareIds = compatibles;
        identification.FirmwareIdLength = platform->CompatibleLength;
    } else if (device->Kind == DmDeviceDescriptionAcpi) {
        acpi = (AcpiDevice_t*)device->Device;
        memcpy(acpiIds, acpi->Ids, acpi->IdLength);
        identification.Kind = DriverIdentityAcpi;
        identification.FirmwareIds = acpiIds;
        identification.FirmwareIdLength = acpi->IdLength;
    }

    // Reserve this attempt, then release the registry lock. A ready driver can
    // call back into DmDevicesRegister, which acquires that same lock.
    device->State = DmDeviceDriverRequested;
    usched_mtx_unlock(&g_dmDevicesLock);

    status = DmDriverFind(deviceId, &identification);
    if (status != OS_EOK) {
        if (status == OS_ENOENT) {
            TRACE("__TryLocateDriver: no driver available for device %u", deviceId);
        } else {
            WARNING("__TryLocateDriver: binding device %u failed: %u", deviceId, status);
        }
        usched_mtx_lock(&g_dmDevicesLock);
        device = DmDeviceFindLocked(deviceId);
        // The lock was released for the lookup. Leave a device alone that a
        // driver registered for meanwhile, or whose removal has started.
        if (device != NULL && device->State == DmDeviceDriverRequested &&
            device->DriverId == UUID_INVALID) {
            device->State = DmDeviceNoDriver;
        }
        usched_mtx_unlock(&g_dmDevicesLock);
    }
}

// The name of a description kind for the log lines of DmDeviceDriverLost.
static const char*
__DescriptionKindName(
    _In_ DmDeviceDescriptionKind_t kind)
{
    switch (kind) {
        case DmDeviceDescriptionGeneric:  return "generic";
        case DmDeviceDescriptionBus:      return "bus";
        case DmDeviceDescriptionUsb:      return "usb";
        case DmDeviceDescriptionPlatform: return "platform";
        case DmDeviceDescriptionAcpi:     return "acpi";
    }
    return "unknown";
}

// Sleeps one poll interval of the cleanup after a driver's exit. Returns
// OS_EOK, or OS_EUNKNOWN when the clock or the sleep failed, which the
// caller logs and treats as the end of its wait.
static oserr_t
__DriverLostSleep(
    _In_ uuid_t deviceId)
{
    struct timespec deadline;
    int             status;

    status = DmTimeFromNow((uint64_t)__DRIVER_LOST_POLL_MS * DM_USEC_PER_MSEC, &deadline);
    if (status != TIME_MONOTONIC) {
        ERROR("DmDeviceDriverLost: device %u cannot read the monotonic clock (%i)", deviceId, status);
        return OS_EUNKNOWN;
    }

    status = usched_job_sleep(&deadline);
    if (status != 0) {
        ERROR("DmDeviceDriverLost: device %u cannot sleep (%i)", deviceId, status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Step 2 of DmDeviceDriverLost: waits until no request but the caller's own
// ones is left. ownRequests is how many the caller holds. Returns OS_EOK, or
// OS_ETIMEOUT with the number of requests still running in *runningOut.
static oserr_t
__WaitForDriverRequests(
    _In_  DmDevice_t*   device,
    _In_  uuid_t        deviceId,
    _In_  unsigned int  ownRequests,
    _Out_ unsigned int* runningOut)
{
    unsigned int waited;
    unsigned int running;

    for (waited = 0;; waited += __DRIVER_LOST_POLL_MS) {
        usched_mtx_lock(&g_dmDevicesLock);
        running = device->ActiveRequests - ownRequests;
        usched_mtx_unlock(&g_dmDevicesLock);

        *runningOut = running;
        if (running == 0) {
            return OS_EOK;
        }
        if (waited >= __DRIVER_LOST_WAIT_MS || __DriverLostSleep(deviceId) != OS_EOK) {
            return OS_ETIMEOUT;
        }
    }
}

// Step 3 of DmDeviceDriverLost: waits until the DMA lease of the driver is
// released and its binding is cleared. Returns OS_EOK, or the last answer of
// DmDmaForgetDriver when the bound is reached or the answer cannot change.
static oserr_t
__WaitForDriverDma(
    _In_ uuid_t   deviceId,
    _In_ uint64_t principal)
{
    unsigned int waited;
    oserr_t      status;

    for (waited = 0;; waited += __DRIVER_LOST_POLL_MS) {
        status = DmDmaForgetDriver(deviceId, principal);
        if (status == OS_EOK) {
            return OS_EOK;
        }

        // Only a lease that is still held, or an event read that was
        // interrupted, can change by waiting. A DMA manager that is gone
        // never releases the lease.
        if (status != OS_EBUSY && status != OS_EINTERRUPTED) {
            return status;
        }
        if (waited >= __DRIVER_LOST_WAIT_MS || __DriverLostSleep(deviceId) != OS_EOK) {
            return status;
        }
    }
}

// Tells if the DMA of a device is known to have ended when its driver is
// cleared. dmaStatus is the answer of the wait for the DMA lease. A lease that is
// still held always means that DMA may run.
static bool
__DmaHasEnded(
    _In_ DmDeviceDescriptionKind_t kind,
    _In_ oserr_t                   dmaStatus,
    _In_ enum DmDmaProof           proof)
{
    if (dmaStatus != OS_EOK) {
        return false;
    }

    switch (proof) {
        case DmDmaProofBus:
            return true;
        case DmDmaProofLease:
            // A USB device does no DMA of its own and has no lease. When its
            // driver ends, its USB controller may still write into the buffers
            // of that driver, because the controller's driver is not told and
            // keeps the pipes open (gap G17 in docs/usb-ethernet-design.md).
            return kind != DmDeviceDescriptionUsb;
        case DmDmaProofNone:
            break;
    }
    return false;
}

// Tells every client of deviced that the device can no longer be used and that
// its DMA has ended (device_update with connected false). The device is still
// in the driver ended state or in removal, so no driver can bind it before the
// event is sent. A protocol_device event of a later driver always comes after
// it.
static void
__SendDeviceGone(
    _In_ DmDevice_t* device,
    _In_ uuid_t      deviceId)
{
    int status;

    // The event is sent under the registry lock alone, as protocol_device is.
    usched_mtx_lock(&g_dmDevicesLock);

    // A client only knows a device from the protocols its driver announced. The
    // list is empty when the driver was cleared before.
    if (device->Protocols.head == NULL && device->ClientNotice != DmClientNoticeDue) {
        usched_mtx_unlock(&g_dmDevicesLock);
        TRACE("DmDeviceDriverLost: device %u had no protocol, so no client knows it", deviceId);
        return;
    }

    device->ClientNotice = DmClientNoticeNone;
    status = sys_device_event_device_update_all(__crt_get_service_server(), deviceId, 0);
    if (status != 0) {
        WARNING("DmDeviceDriverLost: telling the clients that device %u is gone failed: %i",
                deviceId, status);
    }
    usched_mtx_unlock(&g_dmDevicesLock);
}

// Step 7 of DmDeviceDriverLost: tells the process that registered the device that
// its driver has ended. That process ends the transfers and mappings its bus still
// holds for the driver, and then removes the device. Must be called with no lock
// held.
static void
__SendDriverEnded(
    _In_ uuid_t                           deviceId,
    _In_ const struct DmDeviceRegistrant* registrant)
{
    int status;

    if (registrant->Client == GRACHT_CONN_INVALID) {
        WARNING("DmDeviceDriverLost: device %u: process %llu cannot be told that the driver has ended",
                deviceId, (unsigned long long)registrant->Principal);
        return;
    }

    status = sys_device_event_driver_ended_single(__crt_get_service_server(), registrant->Client, deviceId);
    if (status != 0) {
        WARNING("DmDeviceDriverLost: device %u: telling process %llu that the driver has ended failed: %i",
                deviceId, (unsigned long long)registrant->Principal, status);
        return;
    }
    NOTICE("DmDeviceDriverLost: device %u: process %llu is told that the driver has ended",
           deviceId, (unsigned long long)registrant->Principal);
}

// Steps 2 to 6 of DmDeviceDriverLost, shared with the removal of a device
// (DmDeviceReleaseDriver). The caller holds one request count on the device,
// which is dropped here, and has made sure that new requests are turned away.
// proof is what the caller knows about the DMA of the device. The clients get
// device_update only when that and the DMA lease show that it has ended.
// Returns OS_EOK with the answer of the wait for the DMA lease in
// *dmaStatusOut, or OS_ETIMEOUT with the number of requests that did not return
// in *runningOut. The driver is then still set.
static oserr_t
__UndoDriver(
    _In_  DmDevice_t*     device,
    _In_  uuid_t          deviceId,
    _In_  uint64_t        principal,
    _In_  enum DmDmaProof proof,
    _Out_ unsigned int*   runningOut,
    _Out_ oserr_t*        dmaStatusOut)
{
    const DmDeviceBusOperations_t* operations;
    list_t                         protocols;
    struct __DmDeviceProtocol*     protocol;
    oserr_t                        requestStatus;
    oserr_t                        dmaStatus;
    bool                           dmaHasEnded;

    // Step 2. A request that never returns may still run a bus callback of
    // the driver, so nothing of its binding is undone. The device keeps
    // refusing requests, binds and driver lookups until it is removed.
    requestStatus = __WaitForDriverRequests(device, deviceId, 1, runningOut);
    if (requestStatus != OS_EOK) {
        DmDeviceRequestRelease(device);
        return OS_ETIMEOUT;
    }

    // Step 3. The DMA record is left as it is when the lease stays. A host
    // that cannot stop its hardware keeps the lease on purpose, as DMA
    // recovery logs, so no driver can bind the device until it is removed.
    dmaStatus = __WaitForDriverDma(deviceId, principal);
    if (dmaStatus == OS_ENOTSUPPORTED) {
        WARNING("DmDeviceDriverLost: device %u keeps the DMA lease of its driver, its host cannot stop DMA",
                deviceId);
    } else if (dmaStatus != OS_EOK) {
        ERROR("DmDeviceDriverLost: device %u still holds the DMA lease of its driver after %u ms: %u",
              deviceId, __DRIVER_LOST_WAIT_MS, dmaStatus);
    }

    // Step 4, with no lock held. The request count keeps Bus.Context alive.
    operations = device->Bus.Operations;
    if (operations != NULL && operations->DriverLost != NULL) {
        operations->DriverLost(device->Bus.Context);
    }

    // Step 5. Clients may free the memory they shared with the driver once they
    // get the event, so it needs proof that DMA has ended.
    dmaHasEnded = __DmaHasEnded(device->Kind, dmaStatus, proof);
    if (dmaHasEnded) {
        __SendDeviceGone(device, deviceId);
    }

    // Step 6, under the locks DmDevicesRegister sets the driver under. The
    // protocols go with the driver, so the record keeps that clients know the
    // device and were not told.
    list_construct(&protocols);
    usched_mtx_lock(&g_dmDmaLock);
    usched_mtx_lock(&g_dmDevicesLock);
    if (!dmaHasEnded && device->Protocols.head != NULL) {
        device->ClientNotice = DmClientNoticeDue;
    }
    while (device->Protocols.head != NULL) {
        protocol = device->Protocols.head->value;
        list_remove(&device->Protocols, &protocol->Header);
        list_append(&protocols, &protocol->Header);
    }
    device->DriverId = UUID_INVALID;
    device->DriverPrincipal = 0;
    if (device->State == DmDeviceDriverEnded) {
        device->State = DmDeviceNoDriver;
    }
    device->ActiveRequests--;
    usched_mtx_unlock(&g_dmDevicesLock);
    usched_mtx_unlock(&g_dmDmaLock);

    // The device may be freed by a removal from here on. Only the copies are
    // touched.
    while (protocols.head != NULL) {
        protocol = protocols.head->value;
        list_remove(&protocols, &protocol->Header);
        free(protocol->Name);
        free(protocol);
    }

    *dmaStatusOut = dmaStatus;
    return OS_EOK;
}

oserr_t
DmDeviceDriverLost(
    _In_ uuid_t   deviceId,
    _In_ uint64_t principal)
{
    const DmDeviceBusOperations_t* operations;
    DmDevice_t*                    device;
    DmDeviceDescriptionKind_t      kind;
    struct DmDeviceRegistrant      registrant;
    unsigned int                   running;
    oserr_t                        dmaStatus;
    oserr_t                        status;
    TRACE("DmDeviceDriverLost(device=%u)", deviceId);

    // Step 1. A device that was only queued for the driver has nothing to
    // undo, and may be matched again.
    usched_mtx_lock(&g_dmDevicesLock);
    device = DmDeviceFindLocked(deviceId);
    if (device == NULL) {
        usched_mtx_unlock(&g_dmDevicesLock);
        TRACE("DmDeviceDriverLost: device %u is gone", deviceId);
        return OS_ENOENT;
    }

    // One cleanup at a time. The removal waits for the driver of this device
    // and does the steps itself.
    if (device->State == DmDeviceRemoving && device->RegistrantPrincipal != 0) {
        usched_mtx_unlock(&g_dmDevicesLock);
        NOTICE("DmDeviceDriverLost: device %u is being removed, its removal cleans up after the driver", deviceId);
        return OS_EBUSY;
    }

    if (device->DriverId == UUID_INVALID) {
        if (device->State == DmDeviceDriverRequested) {
            device->State = DmDeviceNoDriver;
        }
        usched_mtx_unlock(&g_dmDevicesLock);
        NOTICE("DmDeviceDriverLost: device %u was only queued for the driver and may get another one", deviceId);
        return OS_ENOENT;
    }

    if (device->DriverPrincipal != principal) {
        usched_mtx_unlock(&g_dmDevicesLock);
        WARNING("DmDeviceDriverLost: device %u is served by another driver", deviceId);
        return OS_EPERMISSIONS;
    }

    if (device->ActiveRequests == UINT_MAX) {
        usched_mtx_unlock(&g_dmDevicesLock);
        ERROR("DmDeviceDriverLost: device %u has no room for the cleanup's request count", deviceId);
        return OS_EOVERFLOW;
    }

    // A published device whose DmDeviceDestroy answered OS_EBUSY keeps its
    // state. That call is made again and finds the device without a driver.
    if (device->State != DmDeviceRemoving) {
        device->State = DmDeviceDriverEnded;
    }
    device->ActiveRequests++;
    kind = device->Kind;
    registrant.Principal = device->RegistrantPrincipal;
    registrant.Client = device->RegistrantClient;
    usched_mtx_unlock(&g_dmDevicesLock);

    operations = device->Bus.Operations;

    // The device may be freed by a removal once its driver is cleared. Only the
    // copies are used after this.
    status = __UndoDriver(device, deviceId, principal, DmDmaProofLease, &running, &dmaStatus);
    if (status != OS_EOK) {
        ERROR("DmDeviceDriverLost: device %u still runs %u requests of its driver after %u ms, "
              "it stays bound to the ended driver until it is removed",
              deviceId, running, __DRIVER_LOST_WAIT_MS);
    } else {
        NOTICE("DmDeviceDriverLost: device %u (%s) is unbound: requests %s, DMA lease %s, bus state %s",
               deviceId, __DescriptionKindName(kind),
               "returned",
               dmaStatus == OS_EOK ? "released" : (dmaStatus == OS_ENOTSUPPORTED ? "kept" : "still held"),
               operations != NULL && operations->DriverLost != NULL ? "released" : "none");
    }

    // Step 7. A device that deviced published has no registering process. A driver
    // that registered its own device, as the PS/2 driver does, has ended with it.
    if (registrant.Principal != 0 && registrant.Principal != principal) {
        __SendDriverEnded(deviceId, &registrant);
    }
    return status;
}

oserr_t
DmDeviceBeginRemoval(
    _In_  uuid_t                  deviceId,
    _In_  uint64_t                principal,
    _Out_ struct DmDeviceRemoval* removalOut)
{
    DmDevice_t* device;

    // Every check comes before the state is changed, as a device never leaves
    // DmDeviceRemoving again.
    usched_mtx_lock(&g_dmDevicesLock);
    device = DmDeviceFindLocked(deviceId);
    if (device == NULL) {
        usched_mtx_unlock(&g_dmDevicesLock);
        WARNING("DmDeviceBeginRemoval: device %u is not registered", deviceId);
        return OS_ENOENT;
    }

    // A device that deviced published itself has no registering process.
    if (principal == 0 || device->RegistrantPrincipal != principal) {
        usched_mtx_unlock(&g_dmDevicesLock);
        WARNING("DmDeviceBeginRemoval: caller %llu did not register device %u",
                (unsigned long long)principal, deviceId);
        return OS_EPERMISSIONS;
    }

    if (device->State == DmDeviceRemoving) {
        usched_mtx_unlock(&g_dmDevicesLock);
        WARNING("DmDeviceBeginRemoval: device %u is being removed already", deviceId);
        return OS_EBUSY;
    }

    foreach (i, &g_devices) {
        DmDevice_t* child = i->value;

        if (child->Device->ParentId == deviceId) {
            uuid_t childId = child->Device->Id;

            usched_mtx_unlock(&g_dmDevicesLock);
            WARNING("DmDeviceBeginRemoval: device %u still has child %u", deviceId, childId);
            return OS_EBUSY;
        }
    }

    removalOut->DriverId = device->DriverId;
    removalOut->DriverPrincipal = device->DriverPrincipal;
    device->State = DmDeviceRemoving;
    usched_mtx_unlock(&g_dmDevicesLock);
    return OS_EOK;
}

oserr_t
DmDeviceReleaseDriver(
    _In_ uuid_t          deviceId,
    _In_ enum DmDmaProof proof)
{
    DmDevice_t*  device;
    uint64_t     principal;
    unsigned int running;
    oserr_t      dmaStatus;
    oserr_t      status;
    bool         dmaHasEnded;

    // Only the removal frees a device in DmDeviceRemoving, so the entry stays
    // valid without a request count.
    usched_mtx_lock(&g_dmDevicesLock);
    device = DmDeviceFindLocked(deviceId);
    usched_mtx_unlock(&g_dmDevicesLock);
    if (device == NULL) {
        ERROR("DmDeviceReleaseDriver: device %u is not registered", deviceId);
        return OS_ENOENT;
    }

    // A cleanup after the driver's exit may have been running when the removal
    // started. It holds a request count until it is done. Wait for it before a
    // count is taken here, or each of the two would wait for the other.
    status = __WaitForDriverRequests(device, deviceId, 0, &running);
    if (status == OS_EOK) {
        usched_mtx_lock(&g_dmDevicesLock);
        if (device->DriverId == UUID_INVALID) {
            // The cleanup after the driver's exit had no proof for a USB device
            // and told no client. The bus has given the proof now.
            dmaHasEnded = __DmaHasEnded(device->Kind, device->DmaLeases == 0 ? OS_EOK : OS_EBUSY, proof);
            usched_mtx_unlock(&g_dmDevicesLock);
            if (dmaHasEnded) {
                __SendDeviceGone(device, deviceId);
            }
            return OS_EOK;
        }
        principal = device->DriverPrincipal;
        device->ActiveRequests++;
        usched_mtx_unlock(&g_dmDevicesLock);

        status = __UndoDriver(device, deviceId, principal, proof, &running, &dmaStatus);
    }

    if (status != OS_EOK) {
        ERROR("DmDeviceReleaseDriver: device %u still runs %u requests after %u ms, it cannot be freed",
              deviceId, running, __DRIVER_LOST_WAIT_MS);
    }
    return status;
}

unsigned int
DmDevicesCount(void)
{
    unsigned int count;

    usched_mtx_lock(&g_dmDevicesLock);
    count = (unsigned int)list_count(&g_devices);
    usched_mtx_unlock(&g_dmDevicesLock);
    return count;
}

int
DmDeviceIsBindable(
    _In_ uuid_t deviceId)
{
    DmDevice_t* device;
    int                bindable;

    usched_mtx_lock(&g_dmDevicesLock);

    device = DmDeviceFindLocked(deviceId);
    bindable = device != NULL && device->State != DmDeviceRemoving &&
        device->State != DmDeviceDriverEnded && (device->Flags & DEVICE_REGISTER_FLAG_LOADDRIVER);

    usched_mtx_unlock(&g_dmDevicesLock);
    return bindable;
}

int
DmDeviceHasBusDisplayDriver(void)
{
    element_t* element;
    int        found = 0;

    // PCI_CLASS_VIDEO (0x03) is packed into bits 16 to 31 of Device->Class.
    usched_mtx_lock(&g_dmDevicesLock);
    _foreach(element, &g_devices) {
        DmDevice_t* device = element->value;
        if (device->Kind == DmDeviceDescriptionBus &&
            device->State == DmDeviceDriverRequested &&
            ((device->Device->Class >> 16) & 0xFFFFU) == 0x03U) {
            found = 1;
            break;
        }
    }
    usched_mtx_unlock(&g_dmDevicesLock);
    return found;
}

oserr_t
DmDeviceEnableDriverBinding(
    _In_ uuid_t deviceId)
{
    DmDevice_t* device;
    TRACE("DmDeviceEnableDriverBinding(device=%u)", deviceId);

    usched_mtx_lock(&g_dmDevicesLock);

    device = DmDeviceFindLocked(deviceId);
    if (device == NULL) {
        TRACE("DmDeviceEnableDriverBinding: device %u was not found", deviceId);
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_ENOENT;
    }

    if (device->State == DmDeviceRemoving) {
        WARNING("DmDeviceEnableDriverBinding: device %u is being removed", deviceId);
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_EBUSY;
    }

    device->Flags |= DEVICE_REGISTER_FLAG_LOADDRIVER;
    usched_mtx_unlock(&g_dmDevicesLock);

#ifndef __OSCONFIG_NODRIVERS
    __TryLocateDriver(deviceId);
#endif
    return OS_EOK;
}

static int
__ValidDeviceRegistration(
    _In_ const DmDeviceRegistration_t* registration)
{
    const Device_t*                description = registration->Description;
    const DmDeviceBusOperations_t* operations = registration->Bus.Operations;

    if (description == NULL) {
        WARNING("__ValidDeviceRegistration: missing description for kind %i", registration->Kind);
        return 0;
    }

    if (operations != NULL) {
        if (operations->AddReference == NULL) {
            WARNING("__ValidDeviceRegistration: kind %i has no AddReference callback",
                    registration->Kind);
            return 0;
        }
        if (operations->Release == NULL) {
            WARNING("__ValidDeviceRegistration: kind %i has no Release callback",
                    registration->Kind);
            return 0;
        }
    } else if (registration->Bus.Context != NULL) {
        WARNING("__ValidDeviceRegistration: kind %i has a context without operations",
                registration->Kind);
        return 0;
    }

    switch (registration->Kind) {
        case DmDeviceDescriptionGeneric:
            if (description->Length != sizeof(Device_t)) {
                WARNING("__ValidDeviceRegistration: generic description length %zu, expected %zu",
                        (size_t)description->Length, sizeof(Device_t));
                return 0;
            }
            return 1;
        case DmDeviceDescriptionBus:
            if (description->Length != sizeof(BusDevice_t)) {
                WARNING("__ValidDeviceRegistration: bus description length %zu, expected %zu",
                        (size_t)description->Length, sizeof(BusDevice_t));
                return 0;
            }
            return 1;
        case DmDeviceDescriptionUsb:
            if (description->Length != sizeof(UsbDevice_t)) {
                WARNING("__ValidDeviceRegistration: USB description length %zu, expected %zu",
                        (size_t)description->Length, sizeof(UsbDevice_t));
                return 0;
            }
            return 1;
        case DmDeviceDescriptionPlatform:
            if (description->Length != sizeof(PlatformDevice_t)) {
                WARNING("__ValidDeviceRegistration: platform description length %zu, expected %zu",
                        (size_t)description->Length, sizeof(PlatformDevice_t));
                return 0;
            }
            if (!PlatformDeviceValidate((const PlatformDevice_t*)description)) {
                WARNING("__ValidDeviceRegistration: platform description for parent %u is invalid",
                        description->ParentId);
                return 0;
            }
            return 1;
        case DmDeviceDescriptionAcpi:
            if (description->Length != sizeof(AcpiDevice_t)) {
                WARNING("__ValidDeviceRegistration: ACPI description length %zu, expected %zu",
                        (size_t)description->Length, sizeof(AcpiDevice_t));
                return 0;
            }
            if (!AcpiDeviceValidate((const AcpiDevice_t*)description)) {
                WARNING("__ValidDeviceRegistration: ACPI description for parent %u is invalid",
                        description->ParentId);
                return 0;
            }
            return 1;
        default:
            WARNING("__ValidDeviceRegistration: unsupported description kind %i", registration->Kind);
            return 0;
    }
}

oserr_t
DmDeviceCreateWithBus(
    _In_  const DmDeviceRegistration_t* registration,
    _In_  unsigned int                  flags,
    _Out_ uuid_t*                       idOut)
{
    DmDevice_t* deviceNode;
    DmDevice_t* parent;
    Device_t*          description;
    oserr_t            status;
    TRACE("DmDeviceCreateWithBus(kind=%i, flags=0x%x)", registration->Kind, flags);

    *idOut = UUID_INVALID;

    if (!__ValidDeviceRegistration(registration)) {
        return OS_EINVALPARAMS;
    }

    deviceNode = calloc(1, sizeof(*deviceNode));
    if (deviceNode == NULL) {
        ERROR("DmDeviceCreateWithBus: failed to allocate device registry entry");
        return OS_EOOM;
    }

    deviceNode->Bus = registration->Bus;
    if (deviceNode->Bus.Operations != NULL) {
        status = deviceNode->Bus.Operations->AddReference(deviceNode->Bus.Context);
        if (status != OS_EOK) {
            WARNING("DmDeviceCreateWithBus: failed to add bus reference: %u", status);
            free(deviceNode);
            return status;
        }
    }

    description = registration->Description;
    ELEMENT_INIT(&deviceNode->Header, 0, deviceNode);
    deviceNode->DriverId = UUID_INVALID;
    deviceNode->DriverPrincipal = 0;
    deviceNode->Device = description;
    deviceNode->Kind = registration->Kind;
    deviceNode->Flags = flags;
    if (registration->Registrant != NULL) {
        deviceNode->RegistrantPrincipal = registration->Registrant->Principal;
        deviceNode->RegistrantClient = registration->Registrant->Client;
    }
    list_construct(&deviceNode->Protocols);

    usched_mtx_lock(&g_dmDevicesLock);
    if (description->ParentId != UUID_INVALID) {
        parent = DmDeviceFindLocked(description->ParentId);
        if (parent == NULL || parent->State == DmDeviceRemoving) {
            WARNING("DmDeviceCreateWithBus: parent %u is absent or being removed",
                    description->ParentId);
            usched_mtx_unlock(&g_dmDevicesLock);
            if (deviceNode->Bus.Operations != NULL) {
                deviceNode->Bus.Operations->Release(deviceNode->Bus.Context);
            }
            free(deviceNode);
            return OS_ENOENT;
        }
    }

    if (g_nextDeviceId == UUID_INVALID) {
        usched_mtx_unlock(&g_dmDevicesLock);
        ERROR("DmDeviceCreateWithBus: every device ID has been given out, no device can be added");
        if (deviceNode->Bus.Operations != NULL) {
            deviceNode->Bus.Operations->Release(deviceNode->Bus.Context);
        }
        free(deviceNode);
        return OS_EOVERFLOW;
    }

    description->Id = g_nextDeviceId++;
    deviceNode->Header.key = (void*)(uintptr_t)description->Id;
    // Once added to the list, the registry is responsible for freeing the
    // description and its allocated strings.
    list_append(&g_devices, &deviceNode->Header);

    *idOut = description->Id;
    TRACE("DmDeviceCreateWithBus: registered device %u, parent %u, kind %i",
          description->Id, description->ParentId, registration->Kind);
    usched_mtx_unlock(&g_dmDevicesLock);

#ifndef __OSCONFIG_NODRIVERS
    if (flags & DEVICE_REGISTER_FLAG_LOADDRIVER) {
        __TryLocateDriver(*idOut);
    }
#endif
    return OS_EOK;
}

oserr_t
DmDeviceCreate(
    _In_  Device_t*                        device,
    _In_  unsigned int                     flags,
    _In_  const struct DmDeviceRegistrant* registrant,
    _Out_ uuid_t*                          idOut)
{
    DmDeviceRegistration_t registration = {
        .Description = device,
        .Kind = DmDeviceDescriptionGeneric,
        .Registrant = registrant
    };
    oserr_t status;
    TRACE("DmDeviceCreate(flags=0x%x)", flags);

    // Older callers provide only the description. Registering a bus address
    // without callbacks gives them no access to bus operations.
    if (device != NULL) {
        if (device->Length == sizeof(BusDevice_t)) {
            registration.Kind = DmDeviceDescriptionBus;
        } else if (device->Length == sizeof(PlatformDevice_t)) {
            registration.Kind = DmDeviceDescriptionPlatform;
        } else if (device->Length == sizeof(UsbDevice_t)) {
            registration.Kind = DmDeviceDescriptionUsb;
        }
    }
    status = DmDeviceCreateWithBus(&registration, flags, idOut);
    if (status != OS_EOK) {
        WARNING("DmDeviceCreate: registration failed: %u", status);
        return status;
    }
    return OS_EOK;
}

void
DmDeviceRefreshDrivers(void)
{
#ifndef __OSCONFIG_NODRIVERS
    DmDevice_t* device;
    uuid_t*            ids;
    size_t             count = 0;
    size_t             index;
    TRACE("DmDeviceRefreshDrivers()");

    // Driver discovery may call back into the registry. Copy IDs under the
    // lock and let __TryLocateDriver check each entry again after unlocking.
    usched_mtx_lock(&g_dmDevicesLock);
    ids = malloc(g_devices.count * sizeof(*ids));
    if (ids == NULL) {
        WARNING("DmDeviceRefreshDrivers: failed to allocate device ID snapshot");
        usched_mtx_unlock(&g_dmDevicesLock);
        return;
    }
    foreach (i, &g_devices) {
        device = i->value;
        if (device->State == DmDeviceNoDriver && (device->Flags & DEVICE_REGISTER_FLAG_LOADDRIVER)) {
            ids[count++] = device->Device->Id;
        }
    }
    usched_mtx_unlock(&g_dmDevicesLock);
    TRACE("DmDeviceRefreshDrivers: refreshing %zu devices", count);
    for (index = 0; index < count; index++) {
        __TryLocateDriver(ids[index]);
    }
    free(ids);
#endif
}

oserr_t
DmDeviceDestroy(
    _In_ uuid_t deviceId)
{
    DmDevice_t*                device;
    struct __DmDeviceProtocol* protocol;
    DeviceIdentification_t*    identification;
    oserr_t                    status;
    TRACE("DmDeviceDestroy(device=%u)", deviceId);

    usched_mtx_lock(&g_dmDevicesLock);

    device = DmDeviceFindLocked(deviceId);
    if (device == NULL) {
        TRACE("DmDeviceDestroy: device %u was not found", deviceId);
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_ENOENT;
    }

    // Stop new users before checking existing ones. On OS_EBUSY, the caller
    // must wait for requests, release DMA leases and remove children, then retry.
    device->State = DmDeviceRemoving;

    if (device->ActiveRequests != 0 || device->DmaLeases != 0) {
        WARNING("DmDeviceDestroy: device %u still has %u requests and %u DMA leases",
                deviceId, device->ActiveRequests, device->DmaLeases);
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_EBUSY;
    }

    foreach (i, &g_devices) {
        if (((DmDevice_t*)i->value)->Device->ParentId == deviceId) {
            WARNING("DmDeviceDestroy: device %u still has child %u",
                    deviceId, ((DmDevice_t*)i->value)->Device->Id);
            usched_mtx_unlock(&g_dmDevicesLock);
            return OS_EBUSY;
        }
    }

    // Hold one request on the device while its kernel registration is removed.
    // A second destroy call sees this count and will not free the entry. The
    // registry mutex is released first, because the DMA mutex and the kernel
    // calls below must not run while it is held.
    device->ActiveRequests++;
    usched_mtx_unlock(&g_dmDevicesLock);
    status = DmDmaRemoveDevice(deviceId);
    if (status != OS_EOK) {
        WARNING("DmDeviceDestroy: device %u DMA removal failed: %u", deviceId, status);
        DmDeviceRequestRelease(device);
        return status;
    }
    usched_mtx_lock(&g_dmDevicesLock);

    if (device->ActiveRequests != 1) {
        // A DMA stop is still allowed while the device is being removed, so it
        // may have added its own request while the registry mutex was released.
        // Leave the device state in place for it.
        device->ActiveRequests--;
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_EBUSY;
    }
    device->ActiveRequests--;

    list_remove(&g_devices, &device->Header);
    usched_mtx_unlock(&g_dmDevicesLock);

    // Do not hold the registry lock while cancelling discovery work. A driver
    // completing startup must see either the live device or ENOENT.
    DmDriverForgetDevice(deviceId);

    while (device->Protocols.head != NULL) {
        protocol = device->Protocols.head->value;
        list_remove(&device->Protocols, &protocol->Header);
        free(protocol->Name);
        free(protocol);
    }

    if (device->Bus.Operations != NULL) {
        device->Bus.Operations->Release(device->Bus.Context);
    }

    identification = &device->Device->Identification;

    free(identification->Description);
    free(identification->Manufacturer);
    free(identification->Product);
    free(identification->Revision);
    free(identification->Serial);
    free(device->Device);
    free(device);
    TRACE("DmDeviceDestroy: removed device %u", deviceId);
    return OS_EOK;
}
