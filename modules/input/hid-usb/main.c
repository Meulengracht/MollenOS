/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 * Human Input Device Driver (Generic)
 */

//#define __TRACE

#include <os/syslog.h>
#include <errno.h>
#include <ddk/convert/device.h>
#include <usb/convert.h>
#include <ds/list.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/device.h>
#include "hid.h"
#include <ioset.h>

#include <ctt_driver_service_server.h>
#include <ctt_input_service_server.h>
#include <ctt_usbhost_service_client.h>
#include <internal/_utils.h>

extern gracht_server_t* __crt_get_module_server(void);

// The devices, from before their setup starts until they are torn down. g_lock
// guards the list, and the RunState and the Recovery of each device. It is never
// held over a wait for anything but g_changed, so taking it never waits.
// g_changed is signalled when a device has left the list and when a recovery has
// ended.
static list_t            g_devices = LIST_INIT;
static struct usched_mtx g_lock;
static struct usched_cnd g_changed;

HIDDevice_t*
HIDDeviceGet(
        _In_ uuid_t deviceId)
{
    return list_find_value(&g_devices, (void*)(uintptr_t)deviceId);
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
    gracht_server_register_protocol(__crt_get_module_server(), &ctt_input_server_protocol);

    // register supported client protocols
    if (ctt_usbhost_client_register(GetGrachtClient(), &g_usbhostEvents)) {
        ERROR("OnLoad: registering the usbhost events failed: %i", errno);
        return OS_EUNKNOWN;
    }

    return UsbInitialize();
}

// Tears a device down. The caller has set HID_DEVICE_LEAVING, and no other job
// does this for the device. A stall recovery of the device is waited for first,
// as its job uses the device. It ends after its current request, and none starts
// for a device that leaves. The device stays on the list until it is stopped, so
// a job that waits for its end finds it until then.
static void
__TearDownDevice(
    _In_ HIDDevice_t*            hidDevice,
    _In_ enum DeviceRemoveReason reason)
{
    usched_mtx_lock(&g_lock);
    while (hidDevice->Recovery != HID_RECOVERY_IDLE) {
        usched_cnd_wait(&g_changed, &g_lock);
    }
    usched_mtx_unlock(&g_lock);

    HIDDeviceStop(hidDevice, reason);

    usched_mtx_lock(&g_lock);
    list_remove(&g_devices, &hidDevice->Header);
    usched_cnd_notify_all(&g_changed);
    usched_mtx_unlock(&g_lock);

    HIDDeviceDestroy(hidDevice);
}

// Takes one device away, whatever it is doing:
// 1. A device that is still set up is marked as leaving. The job that sets it up
//    tears it down when its current step returns. Freeing it here would take the
//    memory away from that job.
// 2. A device that leaves already is torn down by another job.
// In both cases this waits until the device has left the list. The device is
// looked up again after each wait, as it is freed by then.
// 3. A ready device is torn down here.
// Returns OS_EOK when the device is gone, or OS_ENOENT when there was none.
static oserr_t
__RemoveDevice(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    HIDDevice_t* hidDevice;
    oserr_t      oserr = OS_ENOENT;

    usched_mtx_lock(&g_lock);
    while ((hidDevice = HIDDeviceGet(deviceId)) != NULL && hidDevice->RunState != HID_DEVICE_READY) {
        if (hidDevice->RunState == HID_DEVICE_STARTING) {
            hidDevice->RunState = HID_DEVICE_LEAVING;
            hidDevice->RemoveReason = reason;
        }
        oserr = OS_EOK;
        usched_cnd_wait(&g_changed, &g_lock);
    }

    if (hidDevice == NULL) {
        usched_mtx_unlock(&g_lock);
        return oserr;
    }
    hidDevice->RunState = HID_DEVICE_LEAVING;
    usched_mtx_unlock(&g_lock);

    __TearDownDevice(hidDevice, reason);
    return OS_EOK;
}

// Returns the ID of the first device on the list, or UUID_INVALID.
static uuid_t
__FirstDevice(void)
{
    uuid_t deviceId = UUID_INVALID;

    usched_mtx_lock(&g_lock);
    if (g_devices.head != NULL) {
        deviceId = ((HIDDevice_t*)g_devices.head->value)->Base->Base.Id;
    }
    usched_mtx_unlock(&g_lock);
    return deviceId;
}

void
OnUnload(void)
{
    uuid_t deviceId;

    // The devices use the pool that UsbCleanup frees, so each one must be gone
    // before it. This also waits for a removal that is running.
    while ((deviceId = __FirstDevice()) != UUID_INVALID) {
        (void)__RemoveDevice(deviceId, DeviceRemoveLeaving);
    }
    UsbCleanup();
}

void
OnRegister(
    _In_ void* context,
    _In_ void* cancellationToken)
{
}

void ctt_driver_register_device_invocation(struct gracht_message* message, const struct sys_device* device)
{
    UsbDevice_t*            usbDevice;
    HIDDevice_t*            hidDevice;
    enum DeviceRemoveReason reason = DeviceRemoveLeaving;
    oserr_t                 oserr;

    // Only usbd registers HID devices, with a USB description.
    if (device->content_type != SYS_DEVICE_CONTENT_USB) {
        ERROR("ctt_driver_register_device_invocation device of content type %u is not a USB device",
              (unsigned int)device->content_type);
        return;
    }

    usbDevice = (UsbDevice_t*)from_sys_device(device);
    if (usbDevice == NULL) {
        ERROR("ctt_driver_register_device_invocation failed to read the device description");
        return;
    }

    hidDevice = HIDDeviceCreate(usbDevice);
    if (hidDevice == NULL) {
        return;
    }

    // The device is on the list before the first wait of its setup, so a removal
    // that comes in meanwhile finds it.
    usched_mtx_lock(&g_lock);
    if (HIDDeviceGet(hidDevice->Base->Base.Id) != NULL) {
        usched_mtx_unlock(&g_lock);
        WARNING("HID %u: the driver has this device already", hidDevice->Base->Base.Id);
        HIDDeviceDestroy(hidDevice);
        return;
    }
    list_append(&g_devices, &hidDevice->Header);
    usched_mtx_unlock(&g_lock);

    oserr = HIDDeviceSetup(hidDevice);

    usched_mtx_lock(&g_lock);
    if (oserr == OS_EOK && hidDevice->RunState == HID_DEVICE_STARTING) {
        hidDevice->RunState = HID_DEVICE_READY;
        usched_mtx_unlock(&g_lock);
        return;
    }

    // The setup failed, or a removal waits for this job.
    if (hidDevice->RunState == HID_DEVICE_LEAVING) {
        reason = hidDevice->RemoveReason;
    } else {
        ERROR("ctt_driver_register_device_invocation failed to create HID device");
    }
    hidDevice->RunState = HID_DEVICE_LEAVING;
    usched_mtx_unlock(&g_lock);
    __TearDownDevice(hidDevice, reason);
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    oserr_t oserr;

    oserr = __RemoveDevice(deviceId, reason);
    if (oserr == OS_EOK) {
        DEBUG("HID %u: the device is gone, the driver let it go", deviceId);
    }
    return oserr;
}

void ctt_driver_get_device_protocols_invocation(struct gracht_message* message, const uuid_t deviceId)
{
    ctt_driver_event_device_protocol_single(__crt_get_module_server(), message->client, deviceId,
                                            "input\0\0\0\0\0\0\0\0\0\0",
                                            SERVICE_CTT_INPUT_ID);
}

// The input types of the HID common library as ctt_input types.
static enum ctt_input_type
__InputType(
    _In_ enum HIDInputType type)
{
    switch (type) {
        case HID_INPUT_TYPE_MOUSE:    return CTT_INPUT_TYPE_MOUSE;
        case HID_INPUT_TYPE_JOYSTICK: return CTT_INPUT_TYPE_JOYSTICK;
        case HID_INPUT_TYPE_GAMEPAD:  return CTT_INPUT_TYPE_GAMEPAD;
        case HID_INPUT_TYPE_KEYBOARD: return CTT_INPUT_TYPE_KEYBOARD;
        case HID_INPUT_TYPE_KEYPAD:   return CTT_INPUT_TYPE_KEYPAD;
        default:                      return CTT_INPUT_TYPE_INVALID;
    }
}

void ctt_input_stat_invocation(struct gracht_message* message, const uuid_t deviceId)
{
    enum HIDInputType types[16];
    size_t            count;
    HIDDevice_t*      hidDevice = HIDDeviceGet(deviceId);
    if (!hidDevice || !hidDevice->State.Collection) {
        ctt_input_event_stats_single(__crt_get_module_server(), message->client, deviceId, CTT_INPUT_TYPE_INVALID);
        return;
    }

    // One stats event per top-level collection with an input type.
    count = HIDStateInputTypes(&hidDevice->State, &types[0], SIZEOF_ARRAY(types));
    for (size_t i = 0; i < count; i++) {
        ctt_input_event_stats_single(__crt_get_module_server(), message->client, deviceId,
                                     __InputType(types[i]));
    }
}

// The job of a stall recovery. The teardown of the device waits until the state
// is HID_RECOVERY_IDLE, so the device is valid until then and not used after.
static void
__RecoverStallJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    HIDDevice_t* hidDevice = argument;
    _CRT_UNUSED(cancellationToken);

    usched_mtx_lock(&g_lock);

    // The state is still HID_RECOVERY_RUNNING after a run without another stall.
    // A device that leaves always ends the loop.
    while (hidDevice->RunState == HID_DEVICE_READY && hidDevice->Recovery != HID_RECOVERY_RUNNING) {
        hidDevice->Recovery = HID_RECOVERY_RUNNING;
        usched_mtx_unlock(&g_lock);
        HIDDeviceRecoverStall(hidDevice);
        usched_mtx_lock(&g_lock);
    }

    hidDevice->Recovery = HID_RECOVERY_IDLE;
    usched_cnd_notify_all(&g_changed);
    usched_mtx_unlock(&g_lock);
}

// Queues the recovery of a stalled endpoint. The recovery must not run in the
// callback of an event. The callback runs in the job that reads the answers of the
// USB controller, so a wait there never gets one.
//
// A device has at most one such job. A queued one has not started, so it clears
// this stall too. For a running one the stall is marked, and the job runs once
// more. That run is needed: the controller drivers report a stall once and keep
// the transfer stopped, so this is a new stall of a transfer that the running
// recovery has started again.
static void
__QueueRecovery(
    _In_ HIDDevice_t* hidDevice)
{
    usched_mtx_lock(&g_lock);
    if (hidDevice->RunState != HID_DEVICE_READY) {
        usched_mtx_unlock(&g_lock);
        return;
    }
    if (hidDevice->Recovery != HID_RECOVERY_IDLE) {
        if (hidDevice->Recovery == HID_RECOVERY_RUNNING) {
            hidDevice->Recovery = HID_RECOVERY_STALLED_AGAIN;
        }
        usched_mtx_unlock(&g_lock);
        return;
    }

    hidDevice->Recovery = HID_RECOVERY_QUEUED;
    if (usched_job_queue(__RecoverStallJob, hidDevice) == UUID_INVALID) {
        // The endpoint stays halted, so the device sends no more reports until it
        // is plugged in again.
        ERROR("HID %u: the job that clears the stall of the interrupt endpoint could not be queued",
              hidDevice->Base->Base.Id);
        hidDevice->Recovery = HID_RECOVERY_IDLE;
    }
    usched_mtx_unlock(&g_lock);
}

static void
__OnTransferStatus(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const uuid_t                       transferId,
    _In_ const enum ctt_usb_transfer_status status,
    _In_ const size_t                       dataIndex)
{
    HIDDevice_t* hidDevice = NULL;
    TRACE("__OnTransferStatus(transferId %p, status %u, dataIndex %" PRIuIN ")",
          (void*)transferId, status, dataIndex);

    foreach(element, &g_devices) {
        HIDDevice_t* i = element->value;
        if (i->TransferId == transferId) {
            hidDevice = i;
            break;
        }
    }

    // Reports and stalls of a device that is not ready are ignored.
    if (hidDevice) {
        HidInterrupt(hidDevice, to_usbcode(status), dataIndex);
        if (status == CTT_USB_TRANSFER_STATUS_STALL) {
            __QueueRecovery(hidDevice);
        }
    }
}

void ctt_driver_ioctl_invocation(
        _In_ struct gracht_message* message,
        _In_ const uuid_t           deviceId,
        _In_ const unsigned int     request,
        _In_ const uint8_t*         out,
        _In_ const uint32_t         out_count)
{
    HIDDevice_t* device = HIDDeviceGet(deviceId);
    if (device == NULL) {
        ctt_driver_ioctl_response(message, NULL, 0, OS_ENOENT);
        return;
    }

    ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
}
