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
 * The x86 versions of the interrupt hooks in arch/interrupts.h that work for both
 * the I/O APIC and the PIC:
 * - the interrupt table index of a line, and the indexes for software interrupts
 * - which lines firmware may fix to a device
 * - the EOI (end of interrupt) after the handlers ran
 * - interrupts sent to another CPU
 */

//#define __TRACE

#include <arch/cpu.h>
#include <x86/layout.h>
#include <arch/interrupts.h>
#include <arch/x86/arch.h>
#include <component/cpu.h>
#include <machine.h>
#include <os/types/interrupt.h>
#include <x86/apic.h>
#include <x86/interrupts.h>
#include <x86/pic.h>

// Vectors 0 to 31 are CPU exceptions. Hardware and software interrupts start at 32.
#define __X86_FIRST_IRQ_VECTOR    32U
// Physical destination IDs reserved for broadcast in xAPIC (8-bit) and x2APIC (32-bit) modes.
#define __X86_XAPIC_BROADCAST_ID  0xFFU
#define __X86_X2APIC_BROADCAST_ID 0xFFFFFFFFU

oserr_t
ArchInterruptTranslateLine(
    _InOut_ int*          line,
    _InOut_ unsigned int* acpiConform,
    _Out_   uint32_t*     tableIndexOut)
{
    int          routedLine = *line;
    unsigned int routedConform = *acpiConform;
    int          index;

    // No line is negative. INTERRUPT_NONE must not reach the overrides, as an unused
    // entry there has the same number as its source line.
    if (routedLine < 0) {
        return OS_EINVALPARAMS;
    }

    // The override comes first, as the table index belongs to the line that the
    // interrupt really arrives on.
    X86InterruptApplyOverride(&routedLine, &routedConform);
    index = X86InterruptLineToTableIndex(routedLine);
    if (index == INTERRUPT_NONE) {
        return OS_EINVALPARAMS;
    }

    *line = routedLine;
    *acpiConform = routedConform;
    *tableIndexOut = (uint32_t)index;
    return OS_EOK;
}

void
ArchInterruptGetSoftwareRange(
    _Out_ uint32_t* firstIndexOut,
    _Out_ uint32_t* countOut)
{
    *firstIndexOut = INTERRUPT_SOFTWARE_BASE;
    *countOut = INTERRUPT_SOFTWARE_END - INTERRUPT_SOFTWARE_BASE;
}

oserr_t
ArchInterruptValidateFixedLine(
    _In_ int line)
{
    // A fixed x86 device line is the number firmware gives: an ISA IRQ (0 to
    // 15) or a GSI, before any MADT interrupt source override. The ACPI bus
    // hands the GSIV of a descriptor on as it is. ArchInterruptTranslateLine
    // applies the override when the line is reserved, so the pin the line ends on
    // may differ from it. This check runs once with that number (__ReserveGroup)
    // and once with the overridden pin (__ResolveGsiv in line.c), so it applies
    // no override itself. The caller checks that an I/O APIC owns the line.
    // An override that moves an ISA IRQ to a pin of another I/O APIC is
    // refused there, as the controller of the number and of the pin differ.
    // Every line must have a physical vector, which is its table index.
    if (X86InterruptLineToTableIndex(line) == INTERRUPT_NONE) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

void
ArchInterruptAcknowledge(
    _In_ uint32_t tableIndex)
{
    // The table index is the vector that the CPU received, so it tells which
    // line sent the interrupt, also when the slot has no reservation. A software
    // interrupt has no line.
    int line = X86InterruptTableIndexToLine(tableIndex);

    // The PIC sends its interrupts to the CPU through the LINT0 input of the
    // local APIC (ExtINT). The local APIC does not record them as in service. An
    // EOI to it would end another interrupt that it does have in service.
    if (GetApicInterruptMode() == InterruptMode_PIC) {
        if (line != INTERRUPT_NONE && line < PIC_LINE_COUNT) {
            PicSendEoi(line);
        } else {
            ApicSendEoi(APIC_NO_GSI);
        }
        return;
    }

    ApicSendEoi(line != INTERRUPT_NONE ? line : APIC_NO_GSI);
}

oserr_t
ArchProcessorSendInterrupt(
    _In_ uuid_t coreId,
    _In_ uuid_t interruptId)
{
    uint32_t vector = LOWORD(interruptId);
    oserr_t  status;

    // Vectors 0 to 31 are CPU exceptions (and UUID_INVALID is 0), and IDT
    // entries end at MAX_SUPPORTED_INTERRUPTS (256). Checking the full low
    // 16 bits rejects out-of-range indexes instead of truncating them to 8 bits.
    if (vector < __X86_FIRST_IRQ_VECTOR || vector >= MAX_SUPPORTED_INTERRUPTS) {
        return OS_EINVALPARAMS;
    }

    status = ApicIsInitialized();
    if (status != OS_EOK) {
        return status;
    }

    // Reject broadcast or out-of-range physical APIC IDs for the active mode.
    if (ApicIsX2Apic()) {
        if (coreId == __X86_X2APIC_BROADCAST_ID) {
            return OS_EINVALPARAMS;
        }
    } else if (coreId >= __X86_XAPIC_BROADCAST_ID) {
        return OS_EINVALPARAMS;
    }

    return ApicSendInterrupt(InterruptTarget_SPECIFIC, coreId, vector);
}

uuid_t
ArchProcessorCoreId(void)
{
    if (ApicIsInitialized() == OS_EOK) {
        return ApicGetLocalId();
    }

    // If the local apic is not initialized this is single-core old system
    // OR we are still in startup phase, and thus we just return the boot-core
    if (GetMachine()->Processor.Cores == NULL) {
        return 0;
    }
    return CpuCoreId(GetMachine()->Processor.Cores);
}
