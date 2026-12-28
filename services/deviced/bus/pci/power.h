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
 * Switches a PCI function on before its driver starts. Firmware may hand a function
 * over in a power state in which it only answers configuration reads (D3), as some
 * PCs do with their I2C controllers.
 */

#ifndef __DEVICED_BUS_PCI_POWER_H__
#define __DEVICED_BUS_PCI_POWER_H__

#include <os/osdefs.h>

struct PciDevice;

/**
 * @brief Brings a function to the power state D0, in which it works, and gives its
 * BARs back their addresses. Called when the function is published, before a driver can
 * be told about it, and only for a function that has a driver.
 *
 * A function in D0 costs a few configuration reads and logs nothing. One without a power
 * management capability is left alone. Every other function logs one debug line, or one
 * error line when it can't be used. The steps are described in power.c.
 *
 * May run a method of firmware and waits for the AML thread then, and may sleep for 10
 * ms. The caller must hold no lock.
 *
 * @param device The function. Its BARs must have their final addresses, and its ACPI
 *               node must have been looked up (PciAcpiNodeFind).
 * @return OS_EOK when the function is in D0 and every BAR has its address. On an error the
 *         function must get no driver. When the state of the host is
 *         PciHostConfigurationUnknown afterwards, the whole host has stopped.
 */
__EXTERN oserr_t
PciPowerOn(
    _InOut_ struct PciDevice* device);

#endif //!__DEVICED_BUS_PCI_POWER_H__
