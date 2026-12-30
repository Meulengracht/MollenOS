/**
 * Copyright 2026, Philip Meulengracht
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
 * The removal of a device that another process has registered (sys_device
 * unregister). usbd asks for it when a USB device was pulled. The steps:
 *
 * 1. The caller must be the process that registered the device, the device
 *    must have no child devices, and no system shutdown may run. Nothing is
 *    changed before all of that is checked.
 * 2. The device becomes DmDeviceRemoving. From then on new requests, DMA binds
 *    and driver lookups are turned away, and a second removal is refused.
 * 3. The driver is asked to let the device go (ctt_driver remove_device), with
 *    no lock held, as it may send requests to deviced meanwhile.
 * 4. The driver of the device is cleared, with the steps that run after the
 *    exit of a driver. The clients of deviced get device_update, but only when
 *    the caller says that the bus has ended the DMA of the device. When the
 *    driver has ended before, they get it now if they were not told then.
 * 5. The device is taken out of the registry and freed.
 *
 * The driver cannot refuse. The hardware is gone, so steps 4 and 5 follow
 * whatever it answers, and its answer only goes back to the caller.
 *
 * When the process of the driver ends during step 3, the job of that exit
 * leaves the device to the removal (DmDeviceDriverLost). An ended process uses
 * the device no more, so its end counts as the answer OS_EOK.
 */

#include <devices.h>
#include <ddk/devices/device.h>
#include <ddk/service/request_wait.h>
#include <os/syslog.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <time-point.h>

#include "device-private.h"
#include "drivers-private.h"

#include <ctt_driver_service_client.h>

// Longest time the driver has to answer remove_device, and how often its answer
// is looked for. DeviceUnregister in libddk waits longer than this.
#define __REMOVAL_DRIVER_LIMIT_MS 10000U
#define __REMOVAL_POLL_MS         10U

static oserr_t
__SendRemoveDevice(
    _In_ uuid_t                  deviceId,
    _In_ uuid_t                  driverId,
    _In_ enum DeviceRemoveReason reason)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driverId);
    struct timespec          deadline;
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    if (DmTimeFromNow((uint64_t)__REMOVAL_DRIVER_LIMIT_MS * DM_USEC_PER_MSEC, &deadline) != TIME_MONOTONIC) {
        ERROR("DmDeviceUnregister: device %u: the clock could not be read, driver %u is not asked",
              deviceId, driverId);
        return OS_EUNKNOWN;
    }

    sent = ctt_driver_remove_device(GetGrachtClient(), &msg.base, deviceId, (unsigned int)reason);
    if (sent != 0) {
        WARNING("DmDeviceUnregister: device %u: the request to driver %u could not be sent (%i)",
                deviceId, driverId, sent);
        return OS_ECONNABORTED;
    }

    status = RequestWait(&msg.base, "driver remove_device", &deadline, __REMOVAL_POLL_MS);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_driver_remove_device_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        ERROR("DmDeviceUnregister: device %u: the answer of driver %u could not be decoded (%i)",
              deviceId, driverId, decoded);
        return OS_EPROTOCOL;
    }
    return result;
}

// Step 3. Returns OS_EOK when the driver uses the device no more, otherwise its
// answer or the error of the request.
static oserr_t
__AskDriver(
    _In_ uuid_t                  deviceId,
    _In_ uuid_t                  driverId,
    _In_ enum DeviceRemoveReason reason)
{
    oserr_t status;

    status = __SendRemoveDevice(deviceId, driverId, reason);
    if (status == OS_EOK) {
        return OS_EOK;
    }

    // The driver never finished setting the device up.
    if (status == OS_ENOENT) {
        return OS_EOK;
    }

    if (DmDriverHasEnded(driverId)) {
        NOTICE("DmDeviceUnregister: device %u: driver %u ended while it was asked", deviceId, driverId);
        return OS_EOK;
    }

    // Some drivers cannot let go of a device yet and say so for every one.
    if (status == OS_ENOTSUPPORTED) {
        DEBUG("DmDeviceUnregister: device %u: driver %u cannot let go of a device and keeps it",
              deviceId, driverId);
    } else {
        ERROR("DmDeviceUnregister: device %u: driver %u did not let go of it: %u", deviceId, driverId, status);
    }
    return status;
}

oserr_t
DmDeviceUnregister(
    _In_ uuid_t       deviceId,
    _In_ uint64_t     principal,
    _In_ unsigned int flags)
{
    struct DmDeviceRemoval  removal;
    enum DeviceRemoveReason reason;
    enum DmDmaProof         proof;
    oserr_t                 driverStatus = OS_EOK;
    oserr_t                 status;
    TRACE("DmDeviceUnregister(device=%u, flags=0x%x)", deviceId, flags);

    if (flags & ~DEVICE_UNREGISTER_FLAG_DMA_ENDED) {
        WARNING("DmDeviceUnregister: device %u: unknown flags 0x%x", deviceId, flags);
        return OS_EINVALPARAMS;
    }

    // Steps 1 and 2. A refusal is logged there.
    status = DmDriverBeginRemoval(deviceId, principal, &removal);
    if (status != OS_EOK) {
        return status;
    }

    // A driver whose process has ended is not asked. The state of the device does
    // not tell, as the job of the exit may not have reached this device yet. A
    // device that waits for a driver that still starts has none yet, and is never
    // sent to it.
    reason = DeviceRemoveGoneBusNotStopped;
    proof  = DmDmaProofNone;
    if (flags & DEVICE_UNREGISTER_FLAG_DMA_ENDED) {
        reason = DeviceRemoveGone;
        proof  = DmDmaProofBus;
    }
    if (removal.DriverId != UUID_INVALID && !DmDriverHasEnded(removal.DriverId)) {
        driverStatus = __AskDriver(deviceId, removal.DriverId, reason);
    }

    // Step 4. The proof comes from the bus and not from the driver, so the
    // clients are told whatever the driver answered. A request that never
    // returns still uses the entry, so the entry stays, in DmDeviceRemoving.
    // This is logged there.
    status = DmDeviceReleaseDriver(deviceId, proof);
    if (status != OS_EOK) {
        return status;
    }

    status = DmDeviceDestroy(deviceId);
    if (status != OS_EOK) {
        ERROR("DmDeviceUnregister: device %u could not be freed: %u", deviceId, status);
        return status;
    }

    // Boot tests read this line. The number of devices shows that a pull leaves
    // nothing behind.
    DEBUG("DmDeviceUnregister: device %u is removed: driver %u answered %u, bus %s, %u devices left",
          deviceId, removal.DriverId, driverStatus,
          reason == DeviceRemoveGone ? "stopped" : "not stopped", DmDevicesCount());
    return driverStatus;
}
