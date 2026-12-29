/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 * Interrupts Interface
 * - Shared kernel interface used by each architecture's interrupt code.
 */

#ifndef __VALI_ARCH_INTERRUPTS_H__
#define __VALI_ARCH_INTERRUPTS_H__

#include <os/osdefs.h>
#include <interrupts/types.h>

/**
 * @brief Initializes the interrupt controller(s) for the platform.
 *
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchInterruptInitialize(void);

/**
 * @brief Returns the interrupt table index for one hardware line after
 * architecture firmware routing.
 *
 * Called when reserving a line whose controller has no Resolve operation.
 * Reserves nothing:
 *   AArch64: index equals the GIC ID (must be a PPI or SPI on this GIC).
 *   x86:     applies MADT interrupt source overrides and ISA defaults.
 *
 * @param line          On input, the line to inspect. On output, the routed line.
 * @param acpiConform   On input, INTERRUPT_ACPICONFORM_* flags. On output, the resolved flags.
 * @param tableIndexOut Receives the interrupt table index.
 * @return OS_EOK, or OS_EINVALPARAMS if the line has no table index. Outputs
 *         are unchanged on failure.
 */
KERNELAPI oserr_t KERNELABI
ArchInterruptTranslateLine(
    _InOut_ int*          line,
    _InOut_ unsigned int* acpiConform,
    _Out_   uint32_t*     tableIndexOut);

/**
 * @brief Returns the contiguous range of interrupt table indexes available for
 * kernel-allocated software interrupts.
 *
 * Reserved architecture indexes (such as the scheduler IPI) are excluded.
 *
 * @param firstIndexOut Receives the first allocatable table index.
 * @param countOut      Receives the number of contiguous indexes.
 */
KERNELAPI void KERNELABI
ArchInterruptGetSoftwareRange(
    _Out_ uint32_t* firstIndexOut,
    _Out_ uint32_t* countOut);

/**
 * @brief Checks whether a line number can be a fixed device interrupt on this
 * architecture.
 *
 * Checks only numbering rules. The caller checks which controller handles the line.
 *
 * @param line Interrupt line as reported by firmware.
 * @return OS_EOK if valid, OS_EINVALPARAMS if invalid, or OS_ENOTSUPPORTED if
 *         fixed device lines are unsupported.
 */
KERNELAPI oserr_t KERNELABI
ArchInterruptValidateFixedLine(
    _In_ int line);

/**
 * @brief Converts an ACPI GSIV (Global System Interrupt Vector) into a kernel
 * interrupt line and validates its trigger and polarity.
 *
 * Called by InterruptLineSourceResolve for GSIV identities
 * (docs/acpi-device-bus-design.md, D18). Reserves nothing.
 *
 * @param gsiv         GSIV from the firmware descriptor.
 * @param acpiFlags    Validated INTERRUPT_ACPICONFORM_* flags with PRESENT and
 *                     FIXED set.
 * @param lineOut      Receives the line. Unchanged on failure.
 * @param acpiFlagsOut Receives resolved flags. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS if the GSIV cannot be a device line, or
 *         OS_ENOTSUPPORTED if the trigger/polarity is unsupported.
 */
KERNELAPI oserr_t KERNELABI
ArchInterruptResolveGsiv(
    _In_  uint32_t      gsiv,
    _In_  unsigned int  acpiFlags,
    _Out_ int*          lineOut,
    _Out_ unsigned int* acpiFlagsOut);

/**
 * @brief Acknowledges an interrupt after dispatch finishes.
 *
 * Called for every dispatched interrupt, including unhandled interrupts and
 * empty table slots. Must not depend on an active reservation in the slot.
 *
 * @param tableIndex Interrupt table index that was dispatched.
 */
KERNELAPI void KERNELABI
ArchInterruptAcknowledge(
    _In_ uint32_t tableIndex);

#endif //!__VALI_ARCH_INTERRUPTS_H__
