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
 *
 * Interrupts Interface
 * - Shared kernel interface used by each architecture's interrupt code.
 */

#ifndef __VALI_ARCH_INTERRUPT_H__
#define __VALI_ARCH_INTERRUPT_H__

#include <os/osdefs.h>
#include <interrupts/types.h>

/**
 * @brief Initializes the interrupts for the platform.
 *
 * @return Status of the initialization.
 */
KERNELAPI oserr_t KERNELABI
ArchInterruptInitialize(void);

/**
 * @brief Gives the interrupt table index of one hardware line, after the firmware
 * routing of the architecture.
 *
 * Called when a line is reserved, for a line whose controller has no Resolve
 * operation (InterruptLineOperations). The shared code picks the line when there
 * is a choice, so an implementation only looks at the one it gets, and reserves
 * nothing:
 *   AArch64  the index is the line, which is a GIC ID. It must be a PPI or an SPI
 *            that this GIC has. Firmware moves no line.
 *   x86      a MADT interrupt source override can move the line to another one and
 *            gives its trigger and polarity. Without an override, an ISA IRQ from a
 *            legacy ACPI descriptor (INTERRUPT_ACPICONFORM_ISA_IRQ) becomes edge
 *            triggered, active high, with the exceptions of
 *            X86InterruptApplyOverride. The index is the vector of the line.
 * The caller still checks that a controller owns the line.
 *
 * @param line          The line to look at. Receives the line it is routed to.
 * @param acpiConform   INTERRUPT_ACPICONFORM_* flags of the line. Receives the
 *                      trigger and polarity to use for the line.
 * @param tableIndexOut Receives the interrupt table index of the line.
 * @return OS_EOK, or OS_EINVALPARAMS for a line without a table index. All three
 *         are unchanged on failure.
 */
KERNELAPI oserr_t KERNELABI
ArchInterruptTranslateLine(
    _InOut_ int*          line,
    _InOut_ unsigned int* acpiConform,
    _Out_   uint32_t*     tableIndexOut);

/**
 * @brief Gives the interrupt table indexes that the kernel can hand out to
 * software interrupts.
 *
 * The shared code picks a free one of them for a software interrupt that names no
 * index. Indexes that the architecture uses for itself, such as the one of the
 * scheduler, are not in the range:
 *   AArch64  the software generated interrupts (SGIs) of the GIC, without the
 *            reserved ones.
 *   x86      the vectors after those of the lines.
 *
 * @param firstIndexOut Receives the first interrupt table index.
 * @param countOut      Receives the number of indexes. They follow each other.
 */
KERNELAPI void KERNELABI
ArchInterruptGetSoftwareRange(
    _Out_ uint32_t* firstIndexOut,
    _Out_ uint32_t* countOut);

/**
 * @brief Checks whether an interrupt line can be a fixed device interrupt
 * source on this architecture.
 *
 * A fixed device line is a hardware interrupt line that firmware assigns to
 * one device, for example a line named in a device tree. A driver reserves
 * exactly that line, and the kernel must not move it to another line.
 *
 * Implementations only check the architecture's interrupt numbering, such as
 * which numbers are shared device lines and which belong to a single CPU.
 * This can run before the interrupt controller is set up, so it cannot know
 * whether the controller has the line. The caller checks which controller
 * owns the line, and ArchInterruptTranslateLine still refuses lines the
 * controller does not have.
 *
 * @param line Interrupt line as given by firmware. May be negative when a
 *             caller converted a large unsigned value.
 * @return OS_EOK if the line can be a fixed device line, OS_EINVALPARAMS if
 *         this line can never be one on this architecture, or
 *         OS_ENOTSUPPORTED if the architecture does not support fixed device
 *         lines at all.
 */
KERNELAPI oserr_t KERNELABI
ArchInterruptValidateFixedLine(
    _In_ int line);

/**
 * @brief Turns an ACPI GSIV (Global System Interrupt Vector) into the
 * interrupt line the kernel uses, or refuses it.
 *
 * InterruptLineSourceResolve calls this for an identity of the GSIV kind
 * (docs/acpi-device-bus-design.md, D18). The architecture decides which line
 * the GSIV is, and whether the line can have the trigger and polarity of the
 * descriptor:
 *   AArch64  the line is the GSIV, which must be a GIC SPI or extended SPI
 *            that has a slot in the interrupt table. The GIC only knows
 *            level high and rising edge, so active low is refused. A GSIV with
 *            INTERRUPT_ACPICONFORM_ISA_IRQ is refused, as Arm has no ISA IRQs.
 *   x86      the GSIV is an ISA IRQ or a GSI. A MADT interrupt source
 *            override for it gives the line, its trigger and its polarity.
 *            Without one, an ISA IRQ from a legacy descriptor gets the default
 *            of the ISA bus, with the exceptions of X86InterruptApplyOverride.
 *            The refusals below look at the flags of the descriptor, before any
 *            of this. A GSIV of 16 or more with
 *            INTERRUPT_ACPICONFORM_ISA_IRQ is refused, as ISA IRQs end at 15.
 *            An I/O APIC takes every trigger and polarity. Without one, the PIC
 *            only knows level low and edge high, so level high and edge low are
 *            refused.
 * This is a hook of its own because only a GSIV is checked for its trigger and
 * polarity, and ArchInterruptTranslateLine must not start to refuse the line of a
 * device tree for them, such as active low on the GIC.
 * The returned flags are the ones that ArchInterruptTranslateLine gives for the same
 * GSIV and flags when the line is reserved. A driver learns from them how its line
 * will behave. They can be passed in again and then stay the same. This call reserves
 * nothing.
 * The caller has already checked the flags, and still checks that a
 * controller owns the line.
 *
 * @param gsiv         The GSIV of the descriptor.
 * @param acpiFlags    INTERRUPT_ACPICONFORM_* flags of the descriptor. Only
 *                     known bits, with INTERRUPT_ACPICONFORM_PRESENT and
 *                     INTERRUPT_ACPICONFORM_FIXED set.
 * @param lineOut      Receives the line. Unchanged on failure.
 * @param acpiFlagsOut Receives the flags the line will have. Only the trigger and
 *                     the polarity can differ from acpiFlags. Unchanged on failure.
 * @return OS_EOK. OS_EINVALPARAMS when the GSIV can't be a device line on
 *         this architecture. OS_ENOTSUPPORTED when the trigger and polarity
 *         can't be used on this architecture.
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
 * Called for every dispatched interrupt, also when no handler handled it or the
 * table slot is empty. The controller waits for its EOI in these cases too, so
 * an implementation must not need a reservation in the slot. The table index,
 * and what the architecture saved when the interrupt arrived, must be enough.
 *
 * @param tableIndex Interrupt table index that was dispatched.
 */
KERNELAPI void KERNELABI
ArchInterruptAcknowledge(
    _In_ uint32_t tableIndex);

/**
 * @brief Sends an inter-processor interrupt to one CPU core.
 *
 * Delivers a software interrupt to the core named by coreId, which may be the
 * calling core. Shared memory stores made before the call become visible to
 * the target core before the interrupt arrives. Returns an error status on
 * failure instead of panicking, so callers choose how to handle delivery
 * failure.
 *
 * @param coreId      Target processor core ID. On x86 this is the Local APIC
 *                    ID. On AArch64 it is the logical CPU index.
 * @param interruptId Interrupt handle returned by InterruptRegister, or a raw
 *                    software interrupt vector or SGI ID such as
 *                    INTERRUPT_SCHEDULER. Only the low 16 bits
 *                    (LOWORD(interruptId)) select the interrupt vector or SGI.
 *                    The upper 16 bits are ignored.
 * @return OS_EOK when the local interrupt controller accepts the request,
 *         OS_EINVALPARAMS when coreId or the interrupt vector or SGI is out of
 *         range on this architecture, OS_ENOENT when the target core does not
 *         exist or its interrupt interface is not ready, OS_ENOTSUPPORTED when
 *         the local interrupt controller is not initialized, or OS_ETIMEOUT
 *         when the controller stays busy.
 */
KERNELAPI oserr_t KERNELABI
ArchProcessorSendInterrupt(
    _In_ uuid_t coreId,
    _In_ uuid_t interruptId);

#endif //!__VALI_ARCH_INTERRUPT_H__
