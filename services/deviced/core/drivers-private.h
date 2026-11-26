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
 * match. For platform devices, the score is the position of the first
 * compatible string supported by the driver, with firmware's first entry
 * preferred. For non-platform devices, a vendor/product match scores 1;
 * otherwise the exact class/subclass pair may match with score 2. A score of
 * zero means no match or malformed platform-compatible data.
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

#endif //!__DEVICED_DRIVERS_PRIVATE_H__
