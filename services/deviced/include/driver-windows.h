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
 * The register windows of a driver manifest ("register-windows"), apart
 * from drivers.h, so a bus can read them without the list types of the
 * driver registry.
 */

#ifndef __DEVICED_DRIVER_WINDOWS_H__
#define __DEVICED_DRIVER_WINDOWS_H__

#include <os/osdefs.h>

// Most register windows one driver manifest may declare.
#define DRIVER_MAX_REGISTER_WINDOWS       2

/**
 * @brief One entry of the manifest key "register-windows": a fixed range of
 * device registers that no firmware table describes, such as the PDC of a
 * Qualcomm SoC for its TLMM driver. deviced registers it when the driver
 * first asks for the resources of its device, and hands it over after the
 * ranges of the firmware (stage N4 of docs/acpi-input-design.md, decision 2
 * of 2026-12-14). Address and Length are in bytes, Length is never 0.
 */
struct DriverRegisterWindow {
    uint64_t Address;
    uint64_t Length;
};

/**
 * @brief The register windows of a driver manifest, Count entries.
 */
struct DriverRegisterWindows {
    uint32_t                    Count;
    struct DriverRegisterWindow Windows[DRIVER_MAX_REGISTER_WINDOWS];
};

/**
 * @brief Copy the register windows from the manifest of the driver with this
 * service endpoint. The same rules as DmDriverControllerManifest apply.
 *
 * @param driverHandle Service endpoint of the driver.
 * @param windows Receives the copy. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a missing pointer, or OS_ENOENT when no
 *         started driver has this endpoint.
 */
__EXTERN oserr_t
DmDriverRegisterWindows(
    _In_  uuid_t                        driverHandle,
    _Out_ struct DriverRegisterWindows* windows);

#endif //!__DEVICED_DRIVER_WINDOWS_H__
