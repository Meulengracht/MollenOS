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
 */

#ifndef __FIRMWARE_INTERRUPT_H__
#define __FIRMWARE_INTERRUPT_H__

#include <os/osdefs.h>

/**
 * @brief An interrupt handled by an Arm Generic Interrupt Controller (GIC).
 */
struct FdtInterrupt {
    // Controller is the controller's firmware ID (phandle).
    uint32_t     Controller;
    // Line is the GIC interrupt number.
    int          Line;
    // Common INTERRUPT_ACPICONFORM_* flags for trigger mode and polarity.
    unsigned int Flags;
};

/**
 * @brief The trigger of a GIC interrupt, as the third cell of an interrupt
 * entry in the device tree gives it. A platform device's interrupt keeps this
 * value in the Type field of struct PlatformInterrupt.
 */
enum FdtGicTrigger {
    // The signal is active high and interrupts when it changes from low to high.
    FdtGicTriggerRisingEdge = 1,
    // The signal is active low and interrupts when it changes from high to low.
    FdtGicTriggerFallingEdge = 2,
    // The interrupt remains asserted while the signal is high.
    FdtGicTriggerLevelHigh = 4,
    // The interrupt remains asserted while the signal is low.
    FdtGicTriggerLevelLow = 8
};

struct FdtResources;

/**
 * @brief Check whether a firmware node is a supported Arm GIC interrupt
 * controller.
 *
 * @param resources Resources for the candidate interrupt controller node.
 * @return Non-zero when the node is marked as an interrupt controller and
 *         matches a supported GIC compatible string, otherwise 0.
 */
__EXTERN int
FdtIsGicInterruptController(
    _In_ const struct FdtResources* resources);

/**
 * @brief Read a shared peripheral interrupt (SPI) description for an Arm GIC.
 *
 * @param resources Resources for the interrupt controller referenced by firmware.
 * @param cells Three big-endian 32-bit device-tree values: interrupt type, number,
 *              and trigger settings. The caller must check that all 12 bytes are
 *              available.
 * @param interrupt Receives the controller ID, GIC line, and settings on success.
 *                  Unchanged on failure.
 * @return OS_EOK on success, or OS_ENOTSUPPORTED for an unsupported controller,
 *         interrupt type, number, or trigger setting.
 */
oserr_t
FdtGicInterrupt(
    _In_  const struct FdtResources* resources,
    _In_  const uint8_t*             cells,
    _Out_ struct FdtInterrupt*       interrupt);

#endif //!__FIRMWARE_INTERRUPT_H__
