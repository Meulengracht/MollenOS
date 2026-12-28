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
 * Shared register lock for x86 interrupt controllers (I/O APIC and legacy PIC).
 */

#ifndef __VALI_X86_INTERRUPT_LOCK_H__
#define __VALI_X86_INTERRUPT_LOCK_H__

#include <os/osdefs.h>

/**
 * @brief Takes the lock of the x86 interrupt controller registers, with local
 * interrupts off: the select and window registers of every I/O APIC, and the
 * IMR and ELCR registers of the legacy PIC.
 *
 * ApicReadIoEntry, ApicWriteIoEntry, the other I/O APIC entry helpers, and the
 * PIC line helpers take this lock themselves. Never take it twice.
 */
KERNELAPI void KERNELABI
X86InterruptLock(void);

/**
 * @brief Releases the lock taken by X86InterruptLock and restores the local
 * interrupt state from before.
 */
KERNELAPI void KERNELABI
X86InterruptUnlock(void);

#endif //!__VALI_X86_INTERRUPT_LOCK_H__
