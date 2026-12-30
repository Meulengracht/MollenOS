/**
 * Copyright 2021, Philip Meulengracht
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
 * Device Manager
 * - Implementation of the device manager in the operating system.
 *   Keeps track of devices, their loaded drivers and bus management.
 */

//#define __TRACE

#include <ddk/convert/device.h>
#include <os/syslog.h>
#include <errno.h>
#include <gracht/client.h>
#include <gracht/server.h>
#include <devices.h>

#include <sys_device_service_server.h>
#include <sys_process_service_client.h>
#include <ctt_driver_service_client.h>

#include "device-private.h"
#include "dma-private.h"
#include "drivers-private.h"
#include "shutdown.h"

void
sys_device_notify_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           driverId,
    _In_ const uuid_t           driverHandle)
{
    TRACE("sys_device_notify_invocation(driver=%u, handle=%u)", driverId, driverHandle);
    if (message->security.source != GRACHT_SECURITY_KERNEL) {
        WARNING("sys_device_notify_invocation: driver %u sent no authenticated credentials", driverId);
        return;
    }
    DmHandleNotify(message->security.principal, driverId, driverHandle);
}

// Fills in the process that registers a device. It gets driver_ended when the
// driver of the device ends, long after its request has been answered. gracht only
// sends an event to a client it has registered, so the client is registered here,
// before the device exists. A driver can take the device and end before the request
// is answered. When the client cannot be registered the device is added all the
// same, as it works. Then nobody cleans up its bus after its driver has ended. The
// registration is never removed. It is one small entry per process.
static void
__GetRegistrant(
    _In_  struct gracht_message*     message,
    _Out_ struct DmDeviceRegistrant* registrantOut)
{
    registrantOut->Principal = message->security.principal;
    registrantOut->Client = GRACHT_CONN_INVALID;
    if (gracht_server_register_client(message) != 0) {
        WARNING("sys_device_register_invocation: process %llu cannot get events, it will not hear of a driver "
                "that ends: %i", (unsigned long long)message->security.principal, errno);
        return;
    }
    registrantOut->Client = message->client;
}

void
sys_device_register_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* sysDevice,
    _In_ const unsigned int       flags)
{
    struct DmDeviceRegistrant  registrant;
    struct DmDeviceRegistrant* process = NULL;
    Device_t*                  device;
    uuid_t                     result = UUID_INVALID;
    oserr_t                    status;
    int                        responseStatus;
    TRACE("sys_device_register_invocation(type=%i, flags=0x%x)", sysDevice->content_type, flags);

    // Platform identities must come from the bus that owns the firmware resources.
    // Accepting them from a driver would allow it to use another controller's resources.
    if (sysDevice->content_type == SYS_DEVICE_CONTENT_PLATFORM) {
        WARNING("sys_device_register_invocation: rejecting driver-supplied platform identity");
        status = OS_ENOTSUPPORTED;
        goto respond;
    }

    // The same holds for ACPI identities, which only the ACPI device bus
    // publishes.
    if (sysDevice->content_type == SYS_DEVICE_CONTENT_ACPI) {
        WARNING("sys_device_register_invocation: rejecting driver-supplied ACPI identity");
        status = OS_ENOTSUPPORTED;
        goto respond;
    }

    device = from_sys_device(sysDevice);
    if (device == NULL) {
        WARNING("sys_device_register_invocation: failed to convert device description");
        status = OS_EINVALPARAMS;
        goto respond;
    }

    // The registry keeps who registered the device, as only that process may
    // remove it. A device from a sender without credentials stays for good.
    if (message->security.source == GRACHT_SECURITY_KERNEL) {
        __GetRegistrant(message, &registrant);
        process = &registrant;
    }

    status = DmDeviceCreate(device, flags, process, &result);
    if (status != OS_EOK) {
        WARNING("sys_device_register_invocation: device registration failed: %u", status);
        // Registration takes ownership only on success.
        free(device->Identification.Description);
        free(device->Identification.Manufacturer);
        free(device->Identification.Product);
        free(device->Identification.Revision);
        free(device->Identification.Serial);
        free(device);
    }

respond:
    responseStatus = sys_device_register_response(message, status, result);
    if (responseStatus != 0) {
        WARNING("sys_device_register_invocation: response for device %u failed: %i",
                result, responseStatus);
    }
}

void
sys_device_unregister_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     flags)
{
    uint64_t principal = 0;
    oserr_t  oserr;
    int      status;
    TRACE("sys_device_unregister_invocation(device=%u, flags=0x%x)", deviceId, flags);

    if (message->security.source == GRACHT_SECURITY_KERNEL) {
        principal = message->security.principal;
    }

    // The removal waits for the driver of the device. This job waits with it,
    // while the service goes on with other requests. The removal logs its
    // failures itself.
    oserr = DmDeviceUnregister(deviceId, principal, flags);
    status = sys_device_unregister_response(message, oserr);
    if (status != 0) {
        WARNING("sys_device_unregister_invocation: response for device %u failed: %i", deviceId, status);
    }
}

void
sys_device_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         data,
    _In_ const uint32_t         data_count)
{
    uint64_t principal = 0;
    oserr_t  oserr;
    int      status;
    TRACE("sys_device_ioctl_invocation(device=%u, request=0x%x, length=%u)",
          deviceId, request, data_count);

    // The request body and reply endpoint say nothing reliable about who the
    // driver is. Only the kernel-supplied principal does. Keep all of its bits
    // until the registry has finished checking it.
    if (message->security.source == GRACHT_SECURITY_KERNEL) {
        principal = message->security.principal;
    }

    // An input request is answered in a buffer of the size of its body, so an
    // empty body leaves no room for an answer. It is refused here, because
    // the copy below is an array of data_count bytes and C does not allow an
    // array of no bytes.
    if ((request & __IOCTL_IN) && data_count == 0) {
        WARNING("sys_device_ioctl_invocation: device %u input request 0x%x has an empty body (%u)",
                deviceId, request, OS_EINVALPARAMS);
        status = sys_device_ioctl_response(message, NULL, 0, OS_EINVALPARAMS);
        if (status != 0) {
            WARNING("sys_device_ioctl_invocation: input response for device %u failed: %i",
                    deviceId, status);
        }
        return;
    }

    // Input requests return device data in the response buffer. The buffer
    // starts as a copy of the request body, so a request can carry selectors
    // such as an interrupt index or a supply name. Every handler validates the
    // copied body before it uses it. The copy lives on the stack. The IPC
    // server takes no message larger than its message size (2048 bytes by
    // default), and that also limits the size of the copy.
    if (request & __IOCTL_IN) {
        uint8_t out[data_count];
        memcpy(out, data, data_count);

        oserr = DmHandleIoctl(
            principal,
            deviceId,
            (enum OSIOCtlRequest)request,
            &out[0],
            data_count
        );

        // DmHandleIoctl logs a failed request. The caller gets oserr.
        status = sys_device_ioctl_response(message, &out[0], data_count, oserr);
        if (status != 0) {
            WARNING("sys_device_ioctl_invocation: input response for device %u failed: %i",
                    deviceId, status);
        }
    } else {
        oserr = DmHandleIoctl(
            principal,
            deviceId,
            (enum OSIOCtlRequest)request,
            (void*)&data[0],
            data_count
        );

        // DmHandleIoctl logs a failed request. The caller gets oserr.
        status = sys_device_ioctl_response(message, NULL, 0, oserr);
        if (status != 0) {
            WARNING("sys_device_ioctl_invocation: output response for device %u failed: %i",
                    deviceId, status);
        }
    }
}

void
sys_device_ioctlex_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const int              direction,
    _In_ const unsigned int     command,
    _In_ const size_t           value,
    _In_ const unsigned int     width)
{
    uint64_t principal = 0;
    size_t   result = 0;
    oserr_t  oserr;
    int      status;
    TRACE("sys_device_ioctlex_invocation(device=%u, direction=%i, command=0x%x, width=%u)",
          deviceId, direction, command, width);

    if (message->security.source == GRACHT_SECURITY_KERNEL) {
        principal = message->security.principal;
    }

    oserr = DmHandleIoctl2(
        principal,
        deviceId,
        direction,
        command,
        value,
        width,
        &result
    );
    if (oserr != OS_EOK) {
        WARNING("sys_device_ioctlex_invocation: device %u command 0x%x failed: %u",
                deviceId, command, oserr);
    }

    status = sys_device_ioctlex_response(message, oserr, result);
    if (status != 0) {
        WARNING("sys_device_ioctlex_invocation: response for device %u failed: %i", deviceId, status);
    }
}

void
sys_device_shutdown_invocation(
    _In_ struct gracht_message* message,
    _In_ const unsigned int     kind)
{
    oserr_t oserr;
    int     status;
    TRACE("sys_device_shutdown_invocation(kind=%u)", kind);

    // The shutdown checks the caller's capabilities and the kind itself.
    // Stopping the drivers can take minutes, and this job waits for them
    // while the service goes on with other requests.
    oserr = DmShutdown(&message->security, kind);
    status = sys_device_shutdown_response(message, oserr);
    if (status != 0) {
        WARNING("sys_device_shutdown_invocation: response failed: %i", status);
    }
}

void
sys_device_get_devices_by_protocol_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint16_t         protocolId)
{
    TRACE("sys_device_get_devices_by_protocol_invocation(protocol=%u)", protocolId);
    DmHandleGetDevicesByProtocol(message, protocolId);
}

static void
__OnDeviceProtocol(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const char*      protocolName,
    _In_ const uint16_t   protocolId)
{
    TRACE("__OnDeviceProtocol(device=%u, protocol=%u, name=%s)",
          deviceId, protocolId, protocolName);
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    DmHandleRegisterProtocol(deviceId, protocolName, protocolId);
}

const struct ctt_driver_client_events g_dmDriverEvents = {
    .device_protocol = __OnDeviceProtocol
};

// processd sends this once for each driver process deviced started, when the
// process is gone. It runs on the client pump, so DmHandleDriverExit only
// queues the work.
static void
__OnChildExited(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     handle,
    _In_ const uint64_t   principal,
    _In_ const int        exitCode,
    _In_ const uint8_t    crashed)
{
    TRACE("__OnChildExited(process=%u, exitCode=%i, crashed=%u)", handle, exitCode, crashed);
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    DmHandleDriverExit(handle, principal, exitCode, crashed != 0);
}

const struct sys_process_client_events g_dmProcessEvents = {
    .child_exited = __OnChildExited
};

void
sys_device_dma_bind_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint64_t         requestId)
{
    OSDmaBindingResult_t binding = { 0 };
    uint32_t             flags = 0;
    oserr_t              status;
    int                  sent;

    if (message->security.source != GRACHT_SECURITY_KERNEL) {
        status = OS_EPERMISSIONS;
    } else {
        status = DmDmaBind(message->security.principal, deviceId, requestId, &binding, &flags);
    }

    if (status != OS_EOK) {
        WARNING("sys_device_dma_bind_invocation: device %u request %llu failed: %u",
                deviceId, (unsigned long long)requestId, status);
    }

    // The binding is saved before we send the reply. If the send fails, the
    // saved binding stays, so the driver can repeat the same request and get
    // the reply again.
    sent = sys_device_dma_bind_response(
        message,
        status,
        binding.Handle,
        binding.Generation,
        flags
    );
    if (sent != 0) {
        WARNING("sys_device_dma_bind_invocation: device %u reply failed: %i", deviceId, sent);
    }
}
