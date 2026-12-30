/**
 * MollenOS
 *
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
 *
 * Usb Hub Device Driver
 */

//#define __TRACE

#include <os/syslog.h>
#include <errno.h>
#include <ddk/convert/device.h>
#include <usb/convert.h>
#include <ds/list.h>
#include <ioset.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/device.h>
#include "hub.h"

#include <ctt_driver_service_server.h>
#include <ctt_usbhub_service_server.h>
#include <ctt_usbhost_service_client.h>
#include <internal/_utils.h>

extern gracht_server_t* __crt_get_module_server(void);

// The hubs, from before their setup starts until they are torn down. g_lock
// guards the list, the RunState and the PortCalls of each hub and the subscriptions
// to the controller drivers. The job that runs the event loop never takes it.
// Subscriptions are sent with it held. A send does not wait, but with this rule the
// event loop does not depend on that. g_changed is signalled when a hub has left the
// list and when the last port call of a hub has ended.
static list_t            g_devices = LIST_INIT;
static struct usched_mtx g_lock;
static struct usched_cnd g_changed;

static HubDevice_t*
__FindDevice(
        _In_ uuid_t deviceId)
{
    return list_find_value(&g_devices, (void*)(uintptr_t)deviceId);
}

// Finds a hub for a request. A hub that is still set up serves none yet, and one
// that leaves serves none any more.
HubDevice_t*
HubDeviceGet(
        _In_ uuid_t deviceId)
{
    HubDevice_t* hubDevice = __FindDevice(deviceId);

    if (hubDevice == NULL || hubDevice->RunState != HUB_DEVICE_READY) {
        return NULL;
    }
    return hubDevice;
}

// Finds the hub of a port call and counts the call, or returns NULL. The hub is not
// freed before __EndPortCall. usbd gives a call up when it takes too long, so a
// removal can come in while the call still runs.
static HubDevice_t*
__BeginPortCall(
    _In_ uuid_t deviceId)
{
    HubDevice_t* hubDevice;

    usched_mtx_lock(&g_lock);
    hubDevice = HubDeviceGet(deviceId);
    if (hubDevice != NULL) {
        hubDevice->PortCalls++;
    }
    usched_mtx_unlock(&g_lock);
    return hubDevice;
}

// Ends a port call. The hub must not be used afterwards.
static void
__EndPortCall(
    _In_ HubDevice_t* hubDevice)
{
    usched_mtx_lock(&g_lock);
    hubDevice->PortCalls--;
    if (hubDevice->PortCalls == 0) {
        usched_cnd_notify_all(&g_changed);
    }
    usched_mtx_unlock(&g_lock);
}

oserr_t OnEvent(struct ioset_event* event)
{
    return OS_ENOTSUPPORTED;
}

static void
__OnTransferStatus(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const uuid_t                       transferId,
    _In_ const enum ctt_usb_transfer_status status,
    _In_ const size_t                       dataIndex);

// The results of the interrupt transfers this driver queues on the USB host
// controller driver.
static const struct ctt_usbhost_client_events g_usbhostEvents = {
    .transfer_status = __OnTransferStatus
};

oserr_t OnLoad(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_changed);

    // Register supported server protocols
    gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    gracht_server_register_protocol(__crt_get_module_server(), &ctt_usbhub_server_protocol);

    // register supported client protocols
    if (ctt_usbhost_client_register(GetGrachtClient(), &g_usbhostEvents)) {
        ERROR("OnLoad: registering the usbhost events failed: %i", errno);
        return OS_EUNKNOWN;
    }

    return UsbInitialize();
}

// Tears a hub down. The caller has set HUB_DEVICE_LEAVING, and no other job does
// this for the hub. The port calls that still run are waited for first. Each ends
// after its current request, and no new one finds the hub. The hub stays on the list
// until it is stopped, so a job that waits for its end finds it until then.
static void
__TearDownDevice(
    _In_ HubDevice_t*            hubDevice,
    _In_ enum DeviceRemoveReason reason)
{
    usched_mtx_lock(&g_lock);
    while (hubDevice->PortCalls != 0) {
        usched_cnd_wait(&g_changed, &g_lock);
    }
    usched_mtx_unlock(&g_lock);

    HubDeviceStop(hubDevice, reason);

    usched_mtx_lock(&g_lock);
    HubUnsubscribe(hubDevice);
    list_remove(&g_devices, &hubDevice->Header);
    usched_cnd_notify_all(&g_changed);
    usched_mtx_unlock(&g_lock);

    HubDeviceDestroy(hubDevice);
}

// Takes one hub away, whatever it is doing:
// 1. A hub whose setup waits for usbd is taken off the list, and this returns at
//    once. usbd may be waiting for this removal itself, and answers the setup
//    only afterwards. The hub holds nothing but memory then, and the job that
//    sets it up frees that when the answer comes. It sends nothing more.
// 2. A hub in any other step of its setup is marked as leaving. The job that sets
//    it up tears it down when its current step returns.
// 3. A hub that leaves already is torn down by another job.
// In cases 2 and 3 this waits until the hub has left the list. The hub is looked
// up again after each wait, as it is freed by then.
// 4. A ready hub is torn down here.
// Returns OS_EOK when the hub is gone, or OS_ENOENT when there was none.
static oserr_t
__RemoveDevice(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    HubDevice_t* hubDevice;
    oserr_t      oserr = OS_ENOENT;

    usched_mtx_lock(&g_lock);
    while ((hubDevice = __FindDevice(deviceId)) != NULL && hubDevice->RunState != HUB_DEVICE_READY) {
        if (hubDevice->RunState == HUB_DEVICE_REGISTERING) {
            hubDevice->RunState = HUB_DEVICE_LEAVING;
            list_remove(&g_devices, &hubDevice->Header);
            usched_mtx_unlock(&g_lock);

            // usbd handles this after the registration that is under way. The setup
            // does not look at its result any more, so it cannot send this.
            if (reason == DeviceRemoveLeaving) {
                UsbHubUnregister(deviceId);
            }
            return OS_EOK;
        }
        if (hubDevice->RunState == HUB_DEVICE_STARTING) {
            hubDevice->RunState = HUB_DEVICE_LEAVING;
            hubDevice->RemoveReason = reason;
        }
        oserr = OS_EOK;
        usched_cnd_wait(&g_changed, &g_lock);
    }

    if (hubDevice == NULL) {
        usched_mtx_unlock(&g_lock);
        return oserr;
    }
    hubDevice->RunState = HUB_DEVICE_LEAVING;
    usched_mtx_unlock(&g_lock);

    __TearDownDevice(hubDevice, reason);
    return OS_EOK;
}

// Returns the ID of the first hub on the list, or UUID_INVALID.
static uuid_t
__FirstDevice(void)
{
    uuid_t deviceId = UUID_INVALID;

    usched_mtx_lock(&g_lock);
    if (g_devices.head != NULL) {
        deviceId = ((HubDevice_t*)g_devices.head->value)->Base->Base.Id;
    }
    usched_mtx_unlock(&g_lock);
    return deviceId;
}

void
OnUnload(void)
{
    uuid_t deviceId;

    // The hubs use the pool that UsbCleanup frees, so each one must be gone
    // before it. This also waits for a removal that is running. A hub whose setup
    // still waits for usbd has nothing in the pool.
    while ((deviceId = __FirstDevice()) != UUID_INVALID) {
        (void)__RemoveDevice(deviceId, DeviceRemoveLeaving);
    }
    UsbCleanup();
}

// Registers the hub with usbd, which must know it before its ports are reported.
// This waits for the topology worker of usbd without a time limit. That worker may
// be waiting for the removal of this very hub, so the state tells a removal not to
// wait for this step.
// Returns false when a removal has taken the hub off the list meanwhile. The caller
// then only frees it. Otherwise statusOut receives the result.
static bool
__RegisterHub(
    _In_  HubDevice_t* hubDevice,
    _Out_ oserr_t*     statusOut)
{
    oserr_t oserr;

    usched_mtx_lock(&g_lock);
    if (HubIsLeaving(hubDevice)) {
        usched_mtx_unlock(&g_lock);
        *statusOut = OS_ECANCELLED;
        return true;
    }
    hubDevice->RunState = HUB_DEVICE_REGISTERING;
    usched_mtx_unlock(&g_lock);

    oserr = UsbHubRegister(hubDevice->Base, (int)hubDevice->PortCount, hubDevice->HubCharacteristics);

    usched_mtx_lock(&g_lock);
    if (HubIsLeaving(hubDevice)) {
        usched_mtx_unlock(&g_lock);
        return false;
    }
    hubDevice->RunState = HUB_DEVICE_STARTING;
    if (oserr != OS_EOK) {
        // The call has left nothing registered, so usbd is not told about the end.
        ERROR("__RegisterHub failed to register hub %u with usb stack: %u", hubDevice->Base->Base.Id, oserr);
    } else {
        hubDevice->Registration = HUB_REGISTERED;

        // The status transfer reports through the events of the controller driver.
        oserr = HubSubscribe(hubDevice);
    }
    usched_mtx_unlock(&g_lock);
    *statusOut = oserr;
    return true;
}

void ctt_driver_register_device_invocation(struct gracht_message* message, const struct sys_device* sysDevice)
{
    UsbDevice_t*            usbDevice;
    HubDevice_t*            hubDevice;
    enum DeviceRemoveReason reason = DeviceRemoveLeaving;
    oserr_t                 oserr;

    // Only usbd registers hubs, with a USB description.
    if (sysDevice->content_type != SYS_DEVICE_CONTENT_USB) {
        ERROR("ctt_driver_register_device_invocation device of content type %u is not a USB device",
              (unsigned int)sysDevice->content_type);
        return;
    }

    usbDevice = (UsbDevice_t*)from_sys_device(sysDevice);
    if (usbDevice == NULL) {
        ERROR("ctt_driver_register_device_invocation failed to read the device description");
        return;
    }

    hubDevice = HubDeviceCreate(usbDevice);
    if (hubDevice == NULL) {
        return;
    }

    // The hub is on the list before the first wait of its setup, so a removal
    // that comes in meanwhile finds it.
    usched_mtx_lock(&g_lock);
    list_append(&g_devices, &hubDevice->Header);
    usched_mtx_unlock(&g_lock);

    oserr = HubDeviceSetup(hubDevice);
    if (oserr == OS_EOK && !__RegisterHub(hubDevice, &oserr)) {
        HubDeviceDestroy(hubDevice);
        return;
    }
    if (oserr == OS_EOK) {
        oserr = HubDeviceStartTransfer(hubDevice);
    }

    usched_mtx_lock(&g_lock);
    if (oserr == OS_EOK && hubDevice->RunState == HUB_DEVICE_STARTING) {
        hubDevice->RunState = HUB_DEVICE_READY;

        // Port notifications can immediately cause rpc events, so we start
        // listening for events
        HubEventsStart(hubDevice);
        usched_mtx_unlock(&g_lock);
        return;
    }

    // The setup failed, or a removal waits for this job.
    if (HubIsLeaving(hubDevice)) {
        reason = hubDevice->RemoveReason;
    } else {
        ERROR("ctt_driver_register_device_invocation failed to create hub device");
    }
    hubDevice->RunState = HUB_DEVICE_LEAVING;
    usched_mtx_unlock(&g_lock);
    __TearDownDevice(hubDevice, reason);
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    oserr_t oserr;

    oserr = __RemoveDevice(deviceId, reason);
    if (oserr == OS_EOK) {
        // Boot tests read this line.
        DEBUG("USB hub %u: the device is gone, the driver let it go", deviceId);
    }
    return oserr;
}

void ctt_driver_get_device_protocols_invocation(struct gracht_message* message, const uuid_t deviceId)
{
    ctt_driver_event_device_protocol_single(__crt_get_module_server(), message->client, deviceId,
                                            "usbhub\0\0\0\0\0\0\0\0\0\0",
                                            SERVICE_CTT_USBHUB_ID);
}

static void
__OnTransferStatus(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const uuid_t                       transferId,
    _In_ const enum ctt_usb_transfer_status status,
    _In_ const size_t                       dataIndex)
{
    HubDevice_t* hubDevice = NULL;
    TRACE("__OnTransferStatus(transferId %p, status %u, dataIndex %" PRIuIN ")",
          (void*)transferId, status, dataIndex);

    foreach(element, &g_devices) {
        HubDevice_t* i = element->value;
        if (i->TransferId == transferId) {
            hubDevice = i;
            break;
        }
    }

    // The first scan of the ports finds what a hub reports before it is ready.
    if (hubDevice && hubDevice->RunState == HUB_DEVICE_READY) {
        HubEventsQueue(hubDevice, to_usbcode(status), dataIndex);
    }
}

// Describes a port for the USB stack. The status word is read by the kind of
// the hub: bit 9 of it means "low speed" on a USB 2 hub and "has power" on a
// SuperSpeed hub.
static inline void __PortStatusToDescriptor(
        _In_ HubDevice_t*         hubDevice,
        _In_ PortStatus_t*        portStatus,
        _In_ USBPortDescriptor_t* descriptor)
{
    struct HubPortState state;

    HubPortStateDecode(hubDevice->Kind, portStatus->Status, &state);
    descriptor->Connected = state.Connected ? 1 : 0;
    descriptor->Enabled   = state.Enabled ? 1 : 0;
    descriptor->Speed     = state.Speed;
}

void ctt_usbhub_query_port_invocation(struct gracht_message* message, const uuid_t deviceId, const uint8_t portId)
{
    USBPortDescriptor_t portDescriptor = {0 };
    HubDevice_t*          hubDevice;
    PortStatus_t          portStatus;
    oserr_t            osStatus;

    hubDevice = __BeginPortCall(deviceId);
    if (!hubDevice) {
        osStatus = OS_ENOENT;
        goto respond;
    }

    osStatus = HubGetPortStatus(hubDevice, portId, &portStatus);
    if (HubIsLeaving(hubDevice)) {
        osStatus = OS_ENOENT;
    } else if (osStatus == OS_EOK) {
        __PortStatusToDescriptor(hubDevice, &portStatus, &portDescriptor);
    }
    __EndPortCall(hubDevice);
respond:
    ctt_usbhub_query_port_response(message, osStatus, (uint8_t*)&portDescriptor, sizeof(USBPortDescriptor_t));
}

void ctt_usbhub_reset_port_invocation(struct gracht_message* message, const uuid_t deviceId, const uint8_t portId)
{
    USBPortDescriptor_t portDescriptor = {0 };
    HubDevice_t*          hubDevice;
    PortStatus_t          portStatus;
    oserr_t            osStatus;

    hubDevice = __BeginPortCall(deviceId);
    if (!hubDevice) {
        osStatus = OS_ENOENT;
        goto respond;
    }

    osStatus = HubResetPort(hubDevice, portId);
    if (osStatus == OS_EOK && !HubIsLeaving(hubDevice)) {
        osStatus = HubGetPortStatus(hubDevice, portId, &portStatus);
    }
    if (HubIsLeaving(hubDevice)) {
        osStatus = OS_ENOENT;
    } else if (osStatus == OS_EOK) {
        __PortStatusToDescriptor(hubDevice, &portStatus, &portDescriptor);
    }
    __EndPortCall(hubDevice);
respond:
    ctt_usbhub_reset_port_response(message, osStatus, (uint8_t*)&portDescriptor, sizeof(USBPortDescriptor_t));
}

void ctt_driver_ioctl_invocation(
        _In_ struct gracht_message* message,
        _In_ const uuid_t           deviceId,
        _In_ const unsigned int     request,
        _In_ const uint8_t*         out,
        _In_ const uint32_t         out_count)
{
    HubDevice_t* device = HubDeviceGet(deviceId);
    if (device == NULL) {
        ctt_driver_ioctl_response(message, NULL, 0, OS_ENOENT);
        return;
    }

    ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
}

void
ctt_usbhub_disable_port_invocation(
    struct gracht_message* message,
    const uuid_t           deviceId,
    const uint8_t          portId)
{
    HubDevice_t*        hub = __BeginPortCall(deviceId);
    PortStatus_t        portStatus;
    USBPortDescriptor_t descriptor = { 0 };
    oserr_t             status = OS_ENOENT;

    if (hub != NULL) {
        // The port must be disabled before usbd can use the default address
        // again. If this fails, usbd handles recovery. A USB 2 port shows
        // that it is disabled in its status. A SuperSpeed port is suspended
        // and stays enabled, so there is nothing to read back.
        status = HubDisablePort(hub, portId);
        if (status == OS_EOK && hub->Kind != HUB_KIND_SUPERSPEED && !HubIsLeaving(hub)) {
            status = HubGetPortStatus(hub, portId, &portStatus);
            if (status == OS_EOK) {
                __PortStatusToDescriptor(hub, &portStatus, &descriptor);
                if (descriptor.Enabled) {
                    status = OS_EBUSY;
                }
            }
        }
        if (HubIsLeaving(hub)) {
            status = OS_ENOENT;
        }
        __EndPortCall(hub);
    }
    ctt_usbhub_disable_port_response(message, status);
}
