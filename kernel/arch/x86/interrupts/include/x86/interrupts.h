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
 * x86 Interrupt Helpers
 * - Interrupt entry, table index of a line, line controllers and MADT interrupt
 *   source overrides.
 */

#ifndef __VALI_ARCH_X86_INTERRUPTS_H__
#define __VALI_ARCH_X86_INTERRUPTS_H__

#include <arch/x86/arch.h>
#include <os/context.h>
#include <os/osdefs.h>
#include <os/types/interrupt.h>
#include <x86/interrupt_lines.h>

/**
 * @brief Allocates storage for x86 MADT interrupt source overrides.
 *
 * @param numberOfInterruptOverrides Number of override entries to allocate.
 * @return OS_EOK or OS_EOOM.
 */
KERNELAPI oserr_t KERNELABI
CreateInterruptOverrides(
    _In_ int numberOfInterruptOverrides);

/**
 * @brief Stores one MADT interrupt source override in the next free slot.
 *
 * @param sourceInterruptLine      Source IRQ from the MADT entry.
 * @param destinationInterruptLine Routed GSI line.
 * @param interruptFlags           MADT polarity and trigger flags.
 * @return OS_EOK, OS_EUNKNOWN when full, or OS_ENOTSUPPORTED without ACPI.
 */
KERNELAPI oserr_t KERNELABI
RegisterInterruptOverride(
    _In_ int          sourceInterruptLine,
    _In_ int          destinationInterruptLine,
    _In_ unsigned int interruptFlags);

/**
 * @brief Applies any matching MADT interrupt source override to a line and
 * its ACPI conform flags. Without one, it gives an ISA IRQ from a legacy ACPI
 * descriptor the default of the ISA bus.
 *
 * When an override matches, *lineInOut becomes the destination GSI. The trigger
 * and polarity bits in *acpiConformInOut are replaced, and
 * INTERRUPT_ACPICONFORM_PRESENT is set, as the override describes the line. The
 * other bits stay. In PIC mode nothing is applied, as an override describes a pin
 * of an I/O APIC.
 *
 * Without an override, a line with INTERRUPT_ACPICONFORM_ISA_IRQ becomes edge
 * triggered, active high. A warning is logged when its descriptor says something
 * else. The descriptor is still used in PIC mode, and for IRQ 1 and IRQ 12 on an AMD
 * Zen CPU (CpuIsAmdZen). A line without the flag does not change.
 *
 * ArchInterruptResolveGsiv returns the same line and flags without a warning. A second
 * call with the original line and the returned flags gives these flags again. It logs no
 * warning, as nothing changes then. An ACPI driver reserves in this way, and the ACPI
 * device bus of deviced logs the change for it.
 *
 * @param lineInOut        Line to check. Updated when an override matches.
 * @param acpiConformInOut ACPI conform flags of the line. Receives the trigger and
 *                         polarity to use.
 */
KERNELAPI void KERNELABI
X86InterruptApplyOverride(
    _InOut_ int*          lineInOut,
    _InOut_ unsigned int* acpiConformInOut);

/**
 * @brief Handles one interrupt. The interrupt stubs (irq_common in _irq.s) call
 * this with interrupts disabled for every vector from 32 up.
 *
 * Runs InterruptHandle and manages the task priority register (TPR) of the
 * local APIC around it. The local APIC holds back every interrupt whose
 * priority class (vector / 16) is not above the class in the TPR. While the
 * handlers run, the TPR holds the vector that is handled, so only an interrupt
 * of a higher class can nest. When the outer interrupt ends, the TPR gets the
 * priority of the thread that runs next (CpuCoreSetPriority). When a nested
 * interrupt ends, it gets the value of the interrupt below it back.
 *
 * @param context    Saved register frame of the interrupted code.
 * @param tableIndex Interrupt table index to dispatch. It is the vector number.
 * @return Context to restore on return from the interrupt.
 */
KERNELAPI Context_t* KERNELABI
X86InterruptHandle(
    _In_ Context_t* context,
    _In_ uint32_t   tableIndex);

/**
 * @brief Creates the line controllers of the machine: one for each I/O APIC that
 * ApicInitialize has mapped, with the pin count of the hardware. A machine
 * without an I/O APIC gets one for the PIC, with lines 0 to 15.
 *
 * Called once on the boot CPU, after ApicInitialize and before any line is
 * reserved. A failure is logged, and the lines of that controller are refused
 * when they are reserved.
 */
KERNELAPI void KERNELABI
X86InterruptCreateLineControllers(void);

#endif //!__VALI_ARCH_X86_INTERRUPTS_H__
