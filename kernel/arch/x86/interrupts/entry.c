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
 * The C entry of every x86 interrupt, called by the stubs in x64/_irq.s and
 * x32/_irq.s. It is the only code that changes the task priority register
 * (TPR) of the local APIC after the core has been set up. The shared interrupt
 * and CPU code knows nothing about it.
 */

#include <x86/interrupts.h>
#include <component/cpu.h>
#include <interrupts/interrupts.h>
#include <x86/apic.h>

Context_t*
X86InterruptHandle(
    _In_ Context_t* context,
    _In_ uint32_t   tableIndex)
{
    SystemCpuCore_t* core = CpuCoreCurrent();
    uint32_t         entryPriority;

    // 1. Raise the priority to the vector that is handled. This must come
    //    before the shared code, which turns interrupts on for the handlers
    //    when the kernel is built with nested interrupts.
    entryPriority = ApicGetTaskPriority();
    ApicSetTaskPriority(tableIndex);

    // 2. Keep the priority of the interrupted thread when this is the outer
    //    interrupt. The scheduler replaces it if it selects another thread.
    //    Interrupts are off, so the active mark cannot change in between.
    if (!InterruptGetActiveStatus()) {
        CpuCoreSetPriority(core, (int)entryPriority);
    }

    // 3. Run the handlers and send the EOI. Interrupts are off again when this
    //    returns, and the active mark is gone if the outer interrupt ended.
    context = InterruptHandle(context, tableIndex);

    // 4. Lower the priority again. A nested interrupt goes back to the vector
    //    that it interrupted. Interrupts that are allowed now are delivered
    //    after the return from the interrupt, which turns interrupts on.
    if (InterruptGetActiveStatus()) {
        ApicSetTaskPriority(entryPriority);
    } else {
        ApicSetTaskPriority((uint32_t)CpuCorePriority(core));
    }
    return context;
}
