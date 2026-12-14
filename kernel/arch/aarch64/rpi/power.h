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
 * Raspberry Pi power-off and reset. See power.c.
 */

#ifndef __VALI_AARCH64_RPI_POWER_H__
#define __VALI_AARCH64_RPI_POWER_H__

#include <firmware/dt/devicetree.h>

/**
 * @brief Finds the power management block of a BCM2835 family SoC
 * (BCM2711 on the Raspberry Pi 4) in the device tree and maps its
 * registers, so a reset later needs no memory mapping.
 *
 * The block is the first enabled node compatible with "brcm,bcm2835-pm-wdt",
 * "brcm,bcm2835-pm" or "brcm,bcm2711-pm". Its first reg entry is translated
 * to a CPU address through the bus ranges (DeviceTreeReadRegister), and must
 * hold at least the registers up to PM_WDOG. Memory must be set up, as the
 * registers are mapped here. When the node has "system-power-controller",
 * as on the Raspberry Pi 4, the block also turns the machine off, through
 * the halt of the boot firmware (see power.c).
 *
 * Without the block the reset uses PSCI when the tree describes it, or is
 * not supported. That is not an error of the boot, so this only logs.
 *
 * @param tree The parsed device tree.
 * @return OS_EOK when the block was found and mapped. OS_ENOENT when the
 *         tree has no such node. OS_EINVALPARAMS when its register range is
 *         too short. OS_EOOM when the registers could not be mapped. Any
 *         other error of DeviceTreeReadRegister.
 */
__EXTERN oserr_t
RpiPowerInitialize(
    _In_ const DeviceTree_t* tree);

#endif //!__VALI_AARCH64_RPI_POWER_H__
