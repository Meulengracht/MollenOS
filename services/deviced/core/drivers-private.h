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
 *
 * The list of drivers as the files in core/ see it: adding a manifest, scoring
 * a manifest against a device, picking a driver for a device, and the notice a
 * driver sends when it is ready. Code outside core/ includes drivers.h instead.
 */

#ifndef __DEVICED_DRIVERS_PRIVATE_H__
#define __DEVICED_DRIVERS_PRIVATE_H__

#include <drivers.h>

struct DmDeviceRemoval;

/**
 * @brief Adds a driver to the list of drivers that can be matched with devices.
 * Discovery must be initialized. The path is copied. On success, discovery
 * keeps driverConfig for as long as the driver entry exists. On failure,
 * driverConfig is left untouched and the caller must free it
 * (DmDriverConfigDestroy).
 *
 * @param driverPath The path to the driver's program.
 * @param driverConfig The settings that describe which devices the driver supports.
 * @return OS_EOK if the driver was added, or an error code if it could not be added.
 */
__EXTERN oserr_t
DmDriverAdd(
    _In_ mstring_t*                  driverPath,
    _In_ struct DriverConfiguration* driverConfig);

/**
 * @brief Checks whether a driver's settings match a device.
 * A positive score means the driver matches; a lower score means a better
 * match. For Device Tree and ACPI devices, the score is the position of the
 * first firmware name (compatible string, or _HID then each _CID) that the
 * driver's manifest lists, with firmware's first entry preferred. So an ACPI
 * _HID match (score 1) always wins over a _CID match. For bus devices, a
 * vendor/product match scores 1; otherwise the exact class/subclass pair may
 * match with score 2. A score of zero means no match or malformed firmware
 * name data.
 *
 * @param configuration The settings that describe which devices the driver supports.
 * @param identification The identifiers and class information for the device.
 * @return A positive match score, or zero if the driver does not match.
 */
__EXTERN unsigned int
DmDriverMatchScore(
    _In_ const struct DriverConfiguration*  configuration,
    _In_ const struct DriverIdentification* identification);

/**
 * @brief Finds the best matching driver for a device and starts or connects it.
 *
 * @param deviceId The ID of the device to find a driver for.
 * @param deviceIdentification The identifiers and class information used to find a match.
 * @return OS_EOK if a matching driver was started or connected, or an error code
 *         if the device cannot be matched or the driver cannot be started or connected.
 */
__EXTERN oserr_t
DmDriverFind(
    _In_ uuid_t                       deviceId,
    _In_ struct DriverIdentification* deviceIdentification);

/**
 * @brief Removes a device from the device lists maintained for drivers.
 * Call this after stopping programs that use the device. This function only
 * clears the driver's tracking information; it does not stop those programs.
 *
 * @param deviceId The ID of the device to remove from the driver lists.
 */
__EXTERN void
DmDriverForgetDevice(
    _In_ uuid_t deviceId);

/**
 * @brief Starts the removal of a device (DmDeviceBeginRemoval), unless the
 * drivers are being stopped for a system shutdown. Takes the driver list lock.
 * Every register_device message is sent under that lock. So when this returns,
 * a driver that has the device was told about it, and a remove_device message
 * cannot overtake that.
 *
 * @param deviceId Device to remove.
 * @param principal Sender identity supplied by the kernel, or 0 without one.
 * @param removalOut Receives the driver and the earlier state on success.
 * @return OS_EBUSY during a system shutdown, otherwise the result of
 *         DmDeviceBeginRemoval.
 */
__EXTERN oserr_t
DmDriverBeginRemoval(
    _In_  uuid_t                  deviceId,
    _In_  uint64_t                principal,
    _Out_ struct DmDeviceRemoval* removalOut);

/**
 * @brief Tells if the process of a driver is known to have ended. Takes the
 * lock of the started drivers.
 *
 * @param driverHandle Endpoint the driver reported.
 * @return Nonzero when the driver has ended.
 */
__EXTERN int
DmDriverHasEnded(
    _In_ uuid_t driverHandle);

/**
 * @brief Accept readiness only from the security group returned by spawn.
 * The caller must obtain principal from kernel-authenticated transport metadata.
 * Duplicate notifications are harmless; conflicting identities or endpoints fail.
 *
 * @param principal Full kernel-authenticated IPC principal.
 * @param driverId Driver entry selected during discovery.
 * @param driverHandle Service endpoint used only to route messages.
 */
__EXTERN void
DmHandleNotify(
    _In_ uint64_t principal,
    _In_ uuid_t   driverId,
    _In_ uuid_t   driverHandle);

/**
 * @brief Handle the child_exited event of a process (protocols/process.gr).
 * deviced asks for it when it starts a driver. Called from the client pump,
 * so it only queues a job, which does the work:
 * - It finds the driver by its process handle under the driver list lock and
 *   checks the principal. An event for a process that is no driver, or with
 *   another principal, is logged as a warning and dropped. A second event of
 *   the same process changes nothing.
 * - The driver becomes DmDriverState_EXITED and is never started again.
 * - It logs one line: NOTICE for exit code 0 without a crash, ERROR otherwise.
 * - Each device of the driver gets DmDeviceDriverLost, which leaves it
 *   without a driver. During a system shutdown the devices are left as they
 *   are.
 * An event that arrives before the answer to the spawn waits for the driver
 * list lock, which DmDriverFind holds until the process handle is stored.
 *
 * @param process Process handle the spawn answered with.
 * @param principal Principal the spawn answered with.
 * @param exitCode The first exit code the process reported.
 * @param crashed Whether the process sent a crash report.
 */
__EXTERN void
DmHandleDriverExit(
    _In_ uuid_t   process,
    _In_ uint64_t principal,
    _In_ int      exitCode,
    _In_ bool     crashed);

/**
 * @brief Where deviced is in a system shutdown (sys_device shutdown).
 */
enum DmShutdownState {
    // No shutdown was asked for. Drivers are started as devices need them.
    DmShutdownNone = 0,
    // The started drivers are being asked to stop. No driver is started.
    DmShutdownRunning,
    // Every started driver was asked to stop. No driver is started.
    DmShutdownDone
};

/**
 * @brief A copy of what the shutdown needs of one started driver.
 * Path points to the driver entry's path, which is never freed.
 */
struct DmStartedDriver {
    uuid_t     Id;
    uuid_t     Handle;
    mstring_t* Path;
};

/**
 * @brief Start the shutdown of the drivers, unless it has started before.
 * From then on DmDriverFind starts no driver process, and fails with OS_EBUSY
 * for a device whose driver does not run yet. Takes the driver list lock.
 *
 * @return The state found. DmShutdownNone means this call started the
 *         shutdown, and the state is DmShutdownRunning now.
 */
__EXTERN enum DmShutdownState
DmDriversShutdownBegin(void);

/**
 * @brief Mark the shutdown of the drivers as finished. Takes the driver list
 * lock.
 */
__EXTERN void
DmDriversShutdownDone(void);

/**
 * @brief Copy the drivers that have reported their endpoint, in the order
 * they reported it. Takes the lock of the started drivers.
 *
 * @param driversOut Receives an array the caller frees with free(), or NULL
 *                   when no driver has started.
 * @param countOut Receives the number of entries.
 * @return OS_EOK, or OS_EOOM when the copy could not be allocated.
 */
__EXTERN oserr_t
DmDriversListStarted(
    _Out_ struct DmStartedDriver** driversOut,
    _Out_ uint32_t*                countOut);

#endif //!__DEVICED_DRIVERS_PRIVATE_H__
