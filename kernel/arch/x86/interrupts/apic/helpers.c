/* MollenOS
 *
 * Copyright 2011 - 2017, Philip Meulengracht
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
 * x86 Advanced Programmable Interrupt Controller Driver
 *  - Helper functions and utility functions
 */
#define __MODULE "APIC"
#define __TRACE

#include <debug.h>
#include <interrupts/interrupts.h>
#include "internal.h"

static uint32_t
__ApicGetVersion(void)
{
    return (ApicReadLocal(APIC_VERSION) & 0xFF);
}

/* This only is something we need to check on 
 * 32-bit processors, all 64 bit cpus must use
 * the integrated APIC */
int ApicIsIntegrated(void) {
#if defined(__x86_64__) || defined(amd64) || defined(__amd64__)
    return 1;
#else
    return (__ApicGetVersion() & 0xF0);
#endif
}

/* Retrieve the max supported LVT for the
 * onboard local apic chip, this is used 
 * for the ESR among others */
int ApicGetMaxLvt(void) {
    uint32_t Version = ApicReadLocal(APIC_VERSION);
    return APIC_INTEGRATED((Version & 0xFF)) ? (((Version) >> 16) & 0xFF) : 2;
}

uuid_t
ApicGetLocalId(void)
{
    uint32_t value = ApicReadLocal(APIC_PROCESSOR_ID);

    // An xAPIC keeps an 8-bit ID in the highest byte of the register.
    if (!ApicIsX2Apic()) {
        value = (value >> 24) & 0xFF;
    }
    return value;
}

uint32_t ApicComputeLogicalDestination(uuid_t coreId) {
    return (1 << ((coreId % 7) + 1)) | (1 << 0);
}

/* Helper for updating the task priority register
 * this register helps us using Lowest-Priority
 * delivery mode, as this controls which cpu to
 * interrupt */
void ApicSetTaskPriority(uint32_t priority) {
    uint32_t Temp = ApicReadLocal(APIC_TASK_PRIORITY);
    Temp &= ~(APIC_PRIORITY_MASK);
    Temp |= (priority & APIC_PRIORITY_MASK);
    ApicWriteLocal(APIC_TASK_PRIORITY, Temp);
}

/* Retrives the current task priority
 * for the current cpu */
uint32_t ApicGetTaskPriority(void) {
    return (ApicReadLocal(APIC_TASK_PRIORITY) & APIC_PRIORITY_MASK);
}

// Names every I/O APIC that is not mapped, as one of them may have the line of
// an EOI that can't be sent.
static void
__ReportUnmappedIoApics(
    _In_ int gsi)
{
    X86IoApic_t* ioApic;

    for (ioApic = ApicGetNextIoApic(NULL); ioApic != NULL; ioApic = ApicGetNextIoApic(ioApic)) {
        if (ioApic->Registers == 0) {
            ERROR("ApicSendEoi: I/O APIC %u at 0x%llx (first GSI %d) is not mapped. The EOI of GSI %d is skipped",
                  ioApic->Id, (unsigned long long)ioApic->PhysicalAddress, ioApic->GsiBase, gsi);
        }
    }
}

/* Sends end of interrupt to the local
 * apic chip, and clears remote IRR in the I/O APIC when the local apic is old.
 * PIC-mode acknowledgement is dispatched in ArchInterruptAcknowledge. */
void ApicSendEoi(int Gsi)
{
    // The EOI register is always written with 0. An x2APIC accepts no other
    // value and raises a general protection fault for it. An xAPIC takes 0 too,
    // so ApicWriteLocal needs no special case for this register.
    //
    // The version is the one of the local APIC. From 0x10 on it is built into
    // the CPU, and the write is all that is needed.
    if (__ApicGetVersion() >= 0x10 || Gsi == APIC_NO_GSI) {
        ApicWriteLocal(APIC_INTERRUPT_ACK, 0);
    }
    else
    {
        // A version below 0x10 is a separate chip (82489DX). The entry in the
        // I/O APIC must be masked and set to edge in order to clear the IRR
        X86IoApic_t* ioApic = ApicGetIoApicByGsi(Gsi);

        if (ioApic == NULL) {
            __ReportUnmappedIoApics(Gsi);
            FATAL(FATAL_SCOPE_KERNEL, "Invalid Gsi %d", Gsi);
            return;
        }

        // Write the masked edge entry, then restore it, in one locked step,
        // then we ACK
        ApicClearIoEntryRemoteIrr(ioApic->Registers, Gsi - ioApic->GsiBase);
        ApicWriteLocal(APIC_INTERRUPT_ACK, 0);
    }
}

irqstatus_t
ApicErrorHandler(
    _In_ InterruptFunctionTable_t* NotUsed,
    _In_ void*                     Context)
{
    _CRT_UNUSED(Context);
    _CRT_UNUSED(NotUsed);
    return IRQSTATUS_HANDLED;
}
