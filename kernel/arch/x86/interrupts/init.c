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
 * The start of the interrupt controllers of x86 (ArchInterruptInitialize):
 * - the handlers for the errors and the timer of the local APIC
 * - the setup of the local APIC and the I/O APICs
 * - the line controllers and the message controller
 */

#define __TRACE

#include <x86/layout.h>
#include <arch/interrupts.h>
#include <arch/x86/arch.h>
#include <x86/apic.h>
#include <x86/cpu.h>
#include <x86/interrupts.h>
#include <interrupts/interrupts.h>
#include <debug.h>

static oserr_t
__InstallSoftwareHandlers(void)
{
    InterruptDescriptor_t deviceInterrupt = { { 0 } };
    uuid_t                id;

    TRACE("__InstallSoftwareHandlers()");

    deviceInterrupt.Vectors[0] = INTERRUPT_NONE;
    deviceInterrupt.Pin = INTERRUPT_NONE;
    
    // Install local apic handlers
    // - LVT Error handler
    deviceInterrupt.Line                  = INTERRUPT_LVTERROR;
    deviceInterrupt.ResourceTable.Handler = ApicErrorHandler;
    id = InterruptRegister(
            &deviceInterrupt,
            INTERRUPT_SOFT | INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE
    );
    if (id == UUID_INVALID) {
        ERROR("__InstallSoftwareHandlers: failed to register LVT error handler");
        return OS_EUNKNOWN;
    }
    
    // - Timer handler
    deviceInterrupt.Line                  = INTERRUPT_SCHEDULER;
    deviceInterrupt.ResourceTable.Handler = ApicTimerHandler;
    id = InterruptRegister(
            &deviceInterrupt,
            INTERRUPT_SOFT | INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE
    );
    if (id == UUID_INVALID) {
        ERROR("__InstallSoftwareHandlers: failed to register APIC timer handler");
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
ArchInterruptInitialize(void)
{
    oserr_t status;

    TRACE("ArchInterruptInitialize()");
    status = __InstallSoftwareHandlers();
    if (status != OS_EOK) {
        return status;
    }

    if (CpuHasFeatures(0, CPUID_FEAT_EDX_APIC) == OS_EOK) {
        status = ApicInitialize();
        if (status != OS_EOK) {
            ERROR("ArchInterruptInitialize: ApicInitialize failed: %u", status);
            return status;
        }
    }
    else {
        ERROR("ArchInterruptInitialize cpu does not have a local apic. This model is too old and not supported.");
        return OS_ENOTSUPPORTED;
    }

    // Interrupts are on already, but no line needs its controller yet. Every I/O
    // APIC pin is masked, except a pin that firmware set up for SMIs or for the
    // PIC, and every device line of the PIC is masked too (PicInitialize). No line
    // can be reserved before this function returns, and an EOI finds its I/O APIC
    // in the records of the APIC code.
    // A controller that can't be created is logged. Its lines are refused, and
    // the boot goes on.
    X86InterruptCreateLineControllers();

    status = X86InterruptRegisterMessageController();
    if (status != OS_EOK) {
        ERROR("ArchInterruptInitialize: X86InterruptRegisterMessageController failed: %u", status);
        return status;
    }
    return OS_EOK;
}
