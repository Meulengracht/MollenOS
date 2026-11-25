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
 * Raspberry Pi firmware module: module lifecycle, the device list, and device
 * registration and teardown. The GPIO and clock controller requests from
 * deviced are handled in service.c.
 *
 * Setup of a device, in this order:
 * 1. RpiFirmwareSetup (firmware.c): DevicePrepare, register window, DMA
 *    context, message page, DeviceStart, board information in the log.
 * 2. The gpio and clock contracts are registered with the module's IPC
 *    server (once per module).
 * 3. The device starts serving: requests for it reach the services.
 * 4. DeviceControllerEnable for GPIO and clock. deviced may send requests
 *    before this returns, which is why step 3 comes first. A kind the device
 *    tree has nothing of (OS_ENOENT) is logged and left out.
 *
 * Teardown runs the other way, and each step is done once:
 * 1. DeviceControllerDisable for the enabled kinds. OS_EBUSY means another
 *    device still uses a clock or a line, so the device keeps serving and
 *    goes on the cleanup list. A cleanup job tries again once a second.
 * 2. The device stops serving. After this no request uses it.
 * 3. RpiFirmwareRelease: message page, DMA context, register window,
 *    DeviceStop. A failure also leaves the device on the cleanup list.
 *
 * Locking:
 * - g_lock serializes registration, unregistration, cleanup and unload.
 *   These call deviced and may hold the lock for a long time.
 * - g_serviceLock protects g_devices and the Serving flag of each device.
 *   A GPIO or clock request holds it while it runs (RpiServiceLockDevice
 *   and RpiServiceUnlock, called from service.c), so stopping to serve
 *   waits for a running request. It is never held across a call to deviced,
 *   because deviced may send a request while it handles our call (during
 *   DeviceControllerEnable) and that request needs this lock.
 * - The firmware's CallLock serializes property calls. Order: g_lock, then
 *   g_serviceLock, then CallLock.
 */

#include <ddk/devices/controller.h>
#include <ddk/devices/device.h>
#include <ddk/utils.h>
#include <ds/list.h>
#include <errno.h>
#include <ioset.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <stdlib.h>

#include <ctt_clock_service_server.h>
#include <ctt_driver_service_server.h>
#include <ctt_gpio_service_server.h>

#include "firmware.h"
#include "service.h"

extern gracht_server_t* __crt_get_module_server(void);

// Time between two passes of the cleanup job over devices whose teardown
// did not finish.
#define __CLEANUP_INTERVAL_S 1

#define __CONTROLLER_KINDS (DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK)

/**
 * @brief One registered mailbox device.
 * Header is keyed by the deviced device ID. Serving is changed under both
 * g_lock and g_serviceLock. Everything else is used under g_lock only.
 */
struct __FirmwareDevice {
    element_t     Header;
    RpiFirmware_t Firmware;
    // DEVICE_CONTROLLER_* kinds deviced accepted and that are not disabled yet.
    uint32_t      EnabledKinds;
    // Requests for this device reach the services.
    bool          Serving;
    // Teardown has started and did not finish yet.
    bool          InCleanup;
    // Repeat check for the Disable failure line, which the cleanup job may
    // hit once a second while another device holds a clock.
    RpiLogLimit_t DisableLimit;
};

static list_t            g_devices = LIST_INIT;
static struct usched_mtx g_lock;
static struct usched_mtx g_serviceLock;
static uuid_t            g_cleanupJob = UUID_INVALID;
static bool              g_protocolsRegistered;

/////////////////////////////////////////////////////////////////////////////
// Device list and serving state.

static void
__SetServing(
    _In_ struct __FirmwareDevice* device,
    _In_ bool                     serving)
{
    // Taking g_serviceLock waits for a request that still runs.
    usched_mtx_lock(&g_serviceLock);
    device->Serving = serving;
    usched_mtx_unlock(&g_serviceLock);
}

static void
__AddDevice(
    _In_ struct __FirmwareDevice* device)
{
    usched_mtx_lock(&g_serviceLock);
    list_append(&g_devices, &device->Header);
    usched_mtx_unlock(&g_serviceLock);
}

static void
__RemoveDevice(
    _In_ struct __FirmwareDevice* device)
{
    usched_mtx_lock(&g_serviceLock);
    list_remove(&g_devices, &device->Header);
    usched_mtx_unlock(&g_serviceLock);
}

// g_lock or g_serviceLock must be held.
static struct __FirmwareDevice*
__FindDevice(
    _In_ uuid_t deviceId)
{
    return list_find_value(&g_devices, (void*)(uintptr_t)deviceId);
}

RpiFirmware_t*
RpiServiceLockDevice(
    _In_ uuid_t deviceId)
{
    struct __FirmwareDevice* device;

    // The lock is taken whether the device serves or not, so the caller
    // always has one RpiServiceUnlock to make.
    usched_mtx_lock(&g_serviceLock);
    device = __FindDevice(deviceId);
    if (device == NULL || !device->Serving) {
        return NULL;
    }
    return &device->Firmware;
}

void
RpiServiceUnlock(void)
{
    usched_mtx_unlock(&g_serviceLock);
}

/////////////////////////////////////////////////////////////////////////////
// Controller kinds.

static const char*
__KindName(
    _In_ uint32_t kind)
{
    return kind == DEVICE_CONTROLLER_GPIO ? "GPIO" : "clock";
}

// Enables one kind on its own, after enabling both together found nothing
// of one of them. OS_ENOENT is logged and is not a failure.
static oserr_t
__EnableKind(
    _In_ struct __FirmwareDevice* device,
    _In_ uint32_t                 kind)
{
    uuid_t  deviceId = device->Firmware.DeviceId;
    oserr_t oserr;

    oserr = DeviceControllerEnable(deviceId, kind);
    if (oserr == OS_EOK) {
        device->EnabledKinds |= kind;
        return OS_EOK;
    }
    if (oserr == OS_ENOENT) {
        NOTICE("RPI-FW %u: the device tree has no %s controller behind this device", deviceId, __KindName(kind));
        return OS_EOK;
    }
    ERROR("RPI-FW %u: enabling the %s controller failed: %u", deviceId, __KindName(kind), oserr);
    return oserr;
}

static oserr_t
__EnableControllers(
    _In_ struct __FirmwareDevice* device)
{
    uuid_t  deviceId = device->Firmware.DeviceId;
    oserr_t oserr;

    oserr = DeviceControllerEnable(deviceId, __CONTROLLER_KINDS);
    if (oserr == OS_EOK) {
        device->EnabledKinds = __CONTROLLER_KINDS;
        return OS_EOK;
    }
    if (oserr != OS_ENOENT) {
        ERROR("RPI-FW %u: enabling the GPIO and clock controllers failed: %u", deviceId, oserr);
        return oserr;
    }

    // At least one kind has nothing behind this device. A failed enable
    // changes nothing, so each kind is tried on its own.
    oserr = __EnableKind(device, DEVICE_CONTROLLER_GPIO);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __EnableKind(device, DEVICE_CONTROLLER_CLOCK);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (device->EnabledKinds == 0) {
        ERROR("RPI-FW %u: the device tree has neither GPIO nor clock controllers behind this device", deviceId);
        return OS_ENOENT;
    }
    return OS_EOK;
}

static oserr_t
__DisableControllers(
    _In_ struct __FirmwareDevice* device)
{
    uuid_t   deviceId = device->Firmware.DeviceId;
    uint32_t heldBack;
    oserr_t  oserr;

    if (device->EnabledKinds == 0) {
        return OS_EOK;
    }

    // OS_ENOENT means deviced has already ended the controller, for example
    // because it removed the device. Nothing is left to disable then.
    // OS_EBUSY means another device still holds a clock or a line.
    oserr = DeviceControllerDisable(deviceId, device->EnabledKinds);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        if (RpiLogShouldWrite(&device->DisableLimit, (uint32_t)oserr, device->EnabledKinds, RpiFailureNone,
                &heldBack)) {
            WARNING("RPI-FW %u: disabling the controllers failed: %u, the device keeps serving, %u repeats not logged",
                deviceId, oserr, heldBack);
        }
        return oserr;
    }
    device->EnabledKinds = 0;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Setup and teardown. g_lock must be held for all of these.

static oserr_t
__RegisterProtocols(void)
{
    int result;

    if (g_protocolsRegistered) {
        return OS_EOK;
    }

    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_gpio_server_protocol);
    if (result) {
        ERROR("RPI-FW: registering the GPIO controller protocol failed: %i", result);
        return OS_EUNKNOWN;
    }

    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_clock_server_protocol);
    if (result) {
        ERROR("RPI-FW: registering the clock controller protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    g_protocolsRegistered = true;
    return OS_EOK;
}

static oserr_t
__StartDevice(
    _In_ struct __FirmwareDevice* device)
{
    oserr_t oserr;

    oserr = RpiFirmwareSetup(&device->Firmware);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __RegisterProtocols();
    if (oserr != OS_EOK) {
        return oserr;
    }

    __SetServing(device, true);
    oserr = __EnableControllers(device);
    if (oserr != OS_EOK) {
        return oserr;
    }
    NOTICE("RPI-FW %u: serving%s%s", device->Firmware.DeviceId,
        (device->EnabledKinds & DEVICE_CONTROLLER_GPIO) ? " GPIO lines" : "",
        (device->EnabledKinds & DEVICE_CONTROLLER_CLOCK) ? " clocks" : "");
    return OS_EOK;
}

static oserr_t
__StopDevice(
    _In_ struct __FirmwareDevice* device)
{
    oserr_t oserr;

    // deviced must stop sending requests before the device stops serving,
    // or requests it still sends would fail.
    oserr = __DisableControllers(device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (device->Serving) {
        __SetServing(device, false);
    }
    return RpiFirmwareRelease(&device->Firmware);
}

// Tears a device down and frees it, or keeps it on the cleanup list when a
// step fails.
static oserr_t
__ReleaseDevice(
    _In_ struct __FirmwareDevice* device)
{
    uuid_t  deviceId = device->Firmware.DeviceId;
    oserr_t oserr;

    oserr = __StopDevice(device);
    if (oserr != OS_EOK) {
        if (!device->InCleanup) {
            WARNING("RPI-FW %u: teardown did not finish (%u), the cleanup job retries it", deviceId, oserr);
        }
        device->InCleanup = true;
        return oserr;
    }

    __RemoveDevice(device);
    free(device);
    NOTICE("RPI-FW %u: device released", deviceId);
    return OS_EOK;
}

static void
__RetryCleanup(void)
{
    element_t* element;
    element_t* next;

    // A device that is freed leaves the list, so the next element is taken
    // first.
    for (element = g_devices.head; element != NULL; element = next) {
        struct __FirmwareDevice* device = element->value;

        next = element->next;
        if (device->InCleanup) {
            (void)__ReleaseDevice(device);
        }
    }
}

static void
__CleanupJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)argument;

    while (!usched_is_cancelled(cancellationToken)) {
        // The sleep fails only when the UTC clock cannot be read. The passes
        // then run back to back until the clock works again.
        if (usched_job_sleep_us((uint64_t)__CLEANUP_INTERVAL_S * USEC_PER_SEC) != 0) {
            WARNING_ONCE(rpi_cleanup_sleep, "RPI-FW: the cleanup job could not sleep: errno %i", errno);
        }

        usched_mtx_lock(&g_lock);
        __RetryCleanup();
        usched_mtx_unlock(&g_lock);
    }
}

static void
__RegisterDevice(
    _In_ uuid_t deviceId)
{
    struct __FirmwareDevice* device;
    oserr_t                  oserr;

    if (__FindDevice(deviceId) != NULL) {
        WARNING("RPI-FW %u: device is already registered or waits for cleanup", deviceId);
        return;
    }

    device = calloc(1, sizeof(struct __FirmwareDevice));
    if (device == NULL) {
        ERROR("RPI-FW %u: allocating the device state failed", deviceId);
        return;
    }
    
    ELEMENT_INIT(&device->Header, (void*)(uintptr_t)deviceId, device);
    RpiFirmwareInitialize(&device->Firmware, deviceId);
    __AddDevice(device);

    oserr = __StartDevice(device);
    if (oserr != OS_EOK) {
        ERROR("RPI-FW %u: setup failed: %u", deviceId, oserr);
        (void)__ReleaseDevice(device);
    }
}

/////////////////////////////////////////////////////////////////////////////
// Module entry points and the driver contract.

oserr_t
OnLoad(void)
{
    int result;

    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_serviceLock, USCHED_MUTEX_PLAIN);

    // deviced registers and unregisters devices through the driver
    // protocol. The gpio and clock contracts follow once a device is set up.
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result) {
        ERROR("RPI-FW: registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }

    g_cleanupJob = usched_job_queue(__CleanupJob, NULL);
    if (g_cleanupJob == UUID_INVALID) {
        ERROR("RPI-FW: queueing the cleanup job failed");
        return OS_EOOM;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
    element_t* element;
    int        exitCode;

    // The exit code is not used, but usched_job_join stores it.
    if (g_cleanupJob != UUID_INVALID) {
        if (usched_job_cancel(g_cleanupJob) != 0) {
            ERROR("RPI-FW: cancelling the cleanup job failed");
            return;
        }
        if (usched_job_join(g_cleanupJob, &exitCode) != 0) {
            ERROR("RPI-FW: waiting for the cleanup job to end failed");
            return;
        }
        g_cleanupJob = UUID_INVALID;
    }

    // One attempt per device.
    usched_mtx_lock(&g_lock);
    _foreach(element, &g_devices) {
        struct __FirmwareDevice* device = element->value;
        device->InCleanup = true;
    }
    __RetryCleanup();
    _foreach(element, &g_devices) {
        struct __FirmwareDevice* device = element->value;
        ERROR("RPI-FW %u: teardown did not finish, the device keeps its resources", device->Firmware.DeviceId);
    }
    usched_mtx_unlock(&g_lock);
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    // The driver has no interrupt or other events of its own. Everything
    // belongs to the IPC server.
    (void)event;
    return OS_ENOENT;
}

oserr_t
OnUnregister(
    _In_ Device_t* device)
{
    struct __FirmwareDevice* firmwareDevice;
    oserr_t                  oserr = OS_ENOENT;

    usched_mtx_lock(&g_lock);
    firmwareDevice = __FindDevice(device->Id);
    if (firmwareDevice != NULL) {
        oserr = __ReleaseDevice(firmwareDevice);
    }
    usched_mtx_unlock(&g_lock);
    return oserr;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    (void)message;

    // Only the platform device of the mailbox matches this driver.
    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR("RPI-FW: device of content type %u is not a platform device", (unsigned int)description->content_type);
        return;
    }

    usched_mtx_lock(&g_lock);
    __RegisterDevice(description->content.platform.id);
    usched_mtx_unlock(&g_lock);
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    // deviced learns that the device is a controller from
    // DeviceControllerEnable, so nothing is published here.
    (void)message;
    (void)deviceId;
}

void
ctt_driver_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         data,
    _In_ const uint32_t         count)
{
    int result;
    (void)deviceId;
    (void)request;
    (void)data;
    (void)count;

    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
    if (result) {
        ERROR("RPI-FW: sending the ioctl answer failed: %i", result);
    }
}

// The DDK's device client calls these for deviced events. The driver does
// not subscribe to any, so both are empty, as in the SDHCI module.
void sys_device_event_protocol_device_invocation(void) { }
void sys_device_event_device_update_invocation(void) { }
