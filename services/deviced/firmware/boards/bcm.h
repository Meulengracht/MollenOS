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
 * The reset controls and the clock of a Broadcom PCI host, as the device tree
 * describes them. See bcm.c.
 */

#ifndef __FIRMWARE_BCM_H__
#define __FIRMWARE_BCM_H__

#include <firmware/bindings/pci.h>

/**
 * @brief Registers and settings needed to reset and clock a Broadcom PCI host.
 */
struct FdtPciDependencies {
    // ResetBase and ResetLength describe the RESCAL hardware used for calibration.
    uint64_t ResetBase;
    uint64_t ResetLength;

    // ClockFrequency is the always-on reference clock frequency in hertz.
    uint32_t ClockFrequency;

    // BridgeResetController and BridgeResetId identify the controller and reset signal for the PCI bridge.
    uint32_t BridgeResetController;
    uint32_t BridgeResetId;

    // BridgeResetBase and BridgeResetLength locate its registers.
    uint64_t BridgeResetBase;
    uint64_t BridgeResetLength;
};

/**
 * @brief Read the reset controls and fixed clock declared for a Broadcom host.
 *
 * A declared clock or reset that this code does not support causes an error.
 * Missing optional resources leave their output fields zero.
 *
 * @param host Host whose reset and clock properties should be read.
 * @param dependencies Receives the reset and clock settings on success. Unchanged on error.
 * @return OS_EOK on success, or an error for malformed or unsupported settings.
 */
extern oserr_t
FdtResolvePciDependencies(
    _In_  const struct FdtPciHost*   host,
    _Out_ struct FdtPciDependencies* dependencies);

#endif //!__FIRMWARE_BCM_H__
