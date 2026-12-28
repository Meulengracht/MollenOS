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
 * x86 CPU interrupt flag helpers (CLI/STI/EFLAGS IF).
 */

#include <arch/irqstate.h>
#include <os/types/register.h>

#define EFLAGS_INTERRUPT_FLAG (1 << 9)

extern void  __cli(void);
extern void  __sti(void);
extern reg_t __getflags(void);

irqstate_t
ArchIrqStateDisable(void)
{
    irqstate_t irqState;

    // Return the previous state so callers such as IRQ spinlocks can restore it.
    irqState = ArchIrqStateSave();
    __cli();
    return irqState;
}

irqstate_t
ArchIrqStateEnable(void)
{
    irqstate_t irqState;

    // Return the previous state so callers can restore it when unwinding.
    irqState = ArchIrqStateSave();
    __sti();
    return irqState;
}

irqstate_t
ArchIrqStateRestore(
    _In_ irqstate_t State)
{
    if (State != 0) {
        return ArchIrqStateEnable();
    }
    return ArchIrqStateDisable();
}

irqstate_t
ArchIrqStateSave(void)
{
    if (__getflags() & EFLAGS_INTERRUPT_FLAG) {
        return 1;
    }
    return 0;
}

int
ArchIrqStateIsDisabled(void)
{
    return !ArchIrqStateSave();
}
