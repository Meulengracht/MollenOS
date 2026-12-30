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
 * MollenOS MCore - Device Manager
 * - Implementation of the device manager in the operating system.
 *   Keeps track of devices, their loaded drivers and bus management.
 */

#ifndef __DEVICES_H__
#define __DEVICES_H__

#include <os/osdefs.h>
#include <os/types/device.h>
#include <device-bus.h>

DECL_STRUCT(Device);
DECL_STRUCT(BusDevice);

/**
 * @brief Initializes the device registry.
 */
extern void
DmDevicesInitialize(void);

/**
 * @brief Tries to find drivers for devices that do not have one yet.
 * Call this after adding drivers so devices that were already registered can
 * also be matched.
 */
extern void
DmDeviceRefreshDrivers(void);

/**
 * @brief Sends a device description to its selected driver.
 * Call only after authenticating readiness against the driver's spawn identity.
 * The driver's principal is saved before the send. If the result of the send is
 * unclear, the assignment stays and the device must not be given to another
 * driver automatically.
 *
 * @param principal Verified principal stored in the driver entry.
 * @param driverHandle Service endpoint that should receive the device.
 * @param deviceId The ID of the device to send.
 * @return OS_EOK if the request was sent, OS_ENOENT if the device is absent or
 *         unavailable for binding, or OS_EEXISTS if it already has a driver.
 *         Other errors indicate that the description could not be serialized
 *         or the request could not be sent.
 */
extern oserr_t
DmDevicesRegister(
    _In_ uint64_t principal,
    _In_ uuid_t   driverHandle,
    _In_ uuid_t   deviceId);

/**
 * @brief Read the endpoint of the driver assigned to a device.
 * Bus code uses this to send requests to a device's driver, for example when
 * the device works as a GPIO or clock controller. Takes the registry lock, so
 * it must not be called with that lock held.
 *
 * @param deviceId The device to look up.
 * @param principal Verified process that must be the assigned driver.
 * @param driverHandle Receives the driver's endpoint on success.
 * @return OS_EOK, OS_ENOENT if the device is absent or being removed, or
 *         OS_EPERMISSIONS if principal is not the assigned driver.
 */
extern oserr_t
DmDeviceGetDriver(
    _In_  uuid_t   deviceId,
    _In_  uint64_t principal,
    _Out_ uuid_t*  driverHandle);

/**
 * @brief Tells whether a driver holds a DMA lease on a device. The lease count
 * of the registry is the only count of DMA users, so a bus asks here before it
 * stops a device or takes its clocks and supplies away.
 *
 * The count is raised before the bus is asked to prepare DMA, and goes down
 * again when the bus refuses. So the answer may be nonzero for a moment for a
 * DMA request that then fails. A stop that is refused for this reason has
 * changed nothing, and the driver can send it again.
 * Mark the device busy before the call when the answer decides about a stop.
 * The bus refuses new DMA for a busy device, so a zero answer then stays true
 * until the device is idle, apart from requests that fail.
 *
 * Takes the registry lock, so it must not be called with that lock held. The
 * caller may hold a bus lock. The registry never takes a bus lock.
 *
 * @param deviceId The device to look up.
 * @return Nonzero while the device has a lease. Zero without one, and for a
 *         device that is not registered, because a device with a lease is
 *         never removed.
 */
extern int
DmDeviceDmaInUse(
    _In_ uuid_t deviceId);

/**
 * @brief Adds a description without request callbacks, optionally finding a driver.
 * This compatibility entry point selects the kind from the description length.
 * A bus description alone does not grant access to bus operations.
 * On success, the registry owns the device description and its allocated
 * identification strings, and frees them when the device is destroyed. On failure,
 * ownership stays with the caller. Set DEVICE_REGISTER_FLAG_LOADDRIVER in flags
 * to look for a driver as soon as the device is added.
 *
 * @param device The device description to add.
 * @param flags Options that control how the device is registered.
 * @param registrant The process that asks for the device, or NULL when deviced
 *        adds it itself. Only that process may remove the device
 *        (DmDeviceUnregister), and it hears when the driver of the device ends.
 * @param idOut Receives the new ID, or UUID_INVALID on failure.
 * @return OS_EOK if the device was added, or an error code if its description
 *         is invalid or the registry could not store it.
 */
extern oserr_t
DmDeviceCreate(
    _In_  Device_t*                        device,
    _In_  unsigned int                     flags,
    _In_  const struct DmDeviceRegistrant* registrant,
    _Out_ uuid_t*                          idOut);

/**
 * @brief Registers an explicit description kind and optional request callbacks.
 * On success, the registry owns the description and its allocated identification
 * strings, and adds a reference to the callback context. Failure leaves ownership
 * with the caller. Callbacks run without the registry lock.
 *
 * @param registration Description, kind and optional callbacks owned by the caller.
 * @param flags Registration options, including whether to look for a driver.
 * @param idOut Receives the new ID, or UUID_INVALID on failure.
 * @return OS_EOK on success, OS_ENOENT when the requested parent is absent or
 *         being removed, or an error from validation, allocation or callback
 *         context reference setup.
 */
extern oserr_t
DmDeviceCreateWithBus(
    _In_  const DmDeviceRegistration_t* registration,
    _In_  unsigned int                  flags,
    _Out_ uuid_t*                       idOut);

/**
 * @brief Allows the registry to look for a driver for an existing device.
 * This is useful when the device was added before it was ready for a driver.
 *
 * @param deviceId The ID of the device to check for a driver.
 * @return OS_EOK if binding was enabled, OS_ENOENT if the device is not registered,
 *         or OS_EBUSY if removal has started.
 */
extern oserr_t
DmDeviceEnableDriverBinding(
    _In_ uuid_t deviceId);

/**
 * @brief Undoes what a driver left behind on one of its devices after the
 * driver's process has ended, and leaves the device without a driver. Runs
 * from the job that handles the driver's exit (drivers.c), with no lock held.
 * The steps, in this order:
 * 1. The device turns new requests, DMA binds and driver lookups away
 *    (DmDeviceDriverEnded). An extra request count keeps the entry alive.
 * 2. Every request of the driver that runs inside deviced returns first.
 * 3. The DMA lease of the driver is released once the kernel's idle event has
 *    been read, and the saved binding is cleared (DmDmaForgetDriver).
 * 4. The bus undoes what it keeps for the driver (DriverLost in device-bus.h).
 * 5. The clients of deviced get device_update with connected false, under the
 *    registry lock.
 * 6. The protocols, the driver and the principal of the device are cleared,
 *    under the DMA lock and the registry lock that DmDevicesRegister takes,
 *    and the device goes back to DmDeviceNoDriver.
 * 7. The process that registered the device gets driver_ended, unless it is the
 *    ended driver itself. It then removes the device (DmDeviceUnregister). This
 *    also happens when step 2 gave up.
 * The event of step 5 says that DMA has ended, so it is only sent when the
 * driver holds no lease after step 3. It is not sent for a USB device, whose
 * controller may still write until the device is removed (DmDeviceUnregister),
 * or for a device without a protocol, which no client knows. When it is not sent
 * for a device with a protocol, the removal of the device sends it. A lease that is
 * released after the wait of step 3 is not announced.
 * Steps 2 and 3 wait with a bound. When the bound of step 2 is reached, a
 * request of the ended driver may still run a bus callback, so the cleanup
 * goes on with step 7: the device stays DmDeviceDriverEnded with its driver, its
 * protocols, its DMA record and its bus state, and only its removal ends
 * that. When the bound of step 3 is reached, an error names the device and
 * the cleanup goes on. A lease on a host
 * that cannot stop its hardware is kept without a wait, with a warning, as
 * DMA recovery keeps the bus guards of such a host. A device that was
 * only queued for the driver (DmDeviceDriverRequested without a driver) goes
 * back to DmDeviceNoDriver and nothing else is done.
 * A device that its registering process is removing is left alone, because
 * only one cleanup may run at a time. DmDeviceUnregister runs these steps for
 * it. Two cleanups would count each other's request in step 2 and wait for it.
 *
 * @param deviceId Device that was queued for or bound to the driver.
 * @param principal Principal of the driver whose process has ended.
 * @return OS_EOK when the device was cleaned up and is unbound, OS_ENOENT when
 *         the device is gone or was only queued, OS_EBUSY when its registering
 *         process is removing it, OS_EPERMISSIONS when another driver serves
 *         it, OS_EOVERFLOW when its request count is full, or OS_ETIMEOUT when
 *         a request of the driver never returned.
 */
extern oserr_t
DmDeviceDriverLost(
    _In_ uuid_t   deviceId,
    _In_ uint64_t principal);

/**
 * @brief Checks whether a registered device may be matched with a driver.
 *
 * @param deviceId The ID of the device to check.
 * @return A nonzero value if the device exists and may be matched; otherwise zero.
 */
extern int
DmDeviceIsBindable(
    _In_ uuid_t deviceId);

/**
 * @brief Checks whether any registered bus device of the video class has a
 * driver lookup running or matched.
 *
 * Used by BootFramebufferEnumerate to avoid starting fb-display alongside a
 * native bus display driver such as virtio-gpu.
 *
 * @return Nonzero if a bus video device is bound or requested; otherwise zero.
 */
extern int
DmDeviceHasBusDisplayDriver(void);

/**
 * @brief Removes a device and frees its description and identification strings.
 * Stop programs using the device before calling this function, and remove its
 * child devices first. This function does not stop those programs or unload a driver.
 *
 * @param deviceId The ID of the device to remove.
 * @return OS_EOK if the device was removed, OS_ENOENT if it was not registered,
 *         or OS_EBUSY if children, active requests or DMA leases remain. Once
 *         removal starts, new requests and binding attempts are rejected. On OS_EBUSY
 *         the registry keeps ownership. Wait for active requests, release DMA
 *         leases and remove child devices before retrying.
 */
extern oserr_t
DmDeviceDestroy(
    _In_ uuid_t deviceId);

#endif //!__DEVICES_H__
