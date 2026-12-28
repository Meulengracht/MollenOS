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
 * x86 Interrupt Controller Register Lock
 * - Shared lock for I/O APIC and legacy PIC register access.
 */

#include <spinlock.h>
#include <x86/interrupt_lock.h>

// Serializes the select and window registers of every I/O APIC and the IMR
// and ELCR registers of the legacy PIC. One-shot lines can be masked from
// interrupt context (docs/interrupt-oneshot-design.md, O9), so the interrupt
// core table lock does not cover every caller. Boot setup in apicinit.c takes
// this lock for each entry that it reads or writes. Only its read of the pin
// count and PicInitialize take no lock. Both run on the boot CPU before any
// line is reserved.
static Spinlock_t g_controllerLock = OS_SPINLOCK_INIT;

void
X86InterruptLock(void)
{
    SpinlockAcquireIrq(&g_controllerLock);
}

void
X86InterruptUnlock(void)
{
    SpinlockReleaseIrq(&g_controllerLock);
}
