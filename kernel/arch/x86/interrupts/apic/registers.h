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
 * The two registers of an I/O APIC's MMIO window.
 * IOREGSEL (offset 0x00) selects one 32-bit register of the I/O APIC, and
 * IOWIN (offset 0x10) reads or writes the selected register. Every CPU uses
 * the same pair, so a select and the access that follows must never be split
 * by another CPU. apicio.c takes the controller lock (X86InterruptLock) around
 * them. The host test testing/x86_ioapic_mask_test.py defines this header's
 * guard and replaces these functions with a model of the registers.
 */

#ifndef __VALI_X86_IOAPIC_REGISTERS_H__
#define __VALI_X86_IOAPIC_REGISTERS_H__

#include <os/osdefs.h>

#define IOAPIC_REGISTER_SELECT 0x00U
#define IOAPIC_REGISTER_WINDOW 0x10U

/**
 * @brief Selects the I/O APIC register that the next window access reaches.
 *
 * @param base  The virtual address of the mapped I/O APIC.
 * @param index The index of the register, for example 0x10 + 2 * pin for the
 *              low half of the redirection entry of a pin.
 */
static inline void
__IoApicSelect(
    _In_ uintptr_t base,
    _In_ uint32_t  index)
{
    *(volatile uint32_t*)(base + IOAPIC_REGISTER_SELECT) = index;
}

/**
 * @brief Reads the selected I/O APIC register.
 *
 * @param base The virtual address of the mapped I/O APIC.
 * @return The value of the selected register.
 */
static inline uint32_t
__IoApicReadWindow(
    _In_ uintptr_t base)
{
    return *(volatile uint32_t*)(base + IOAPIC_REGISTER_WINDOW);
}

/**
 * @brief Writes the selected I/O APIC register.
 *
 * @param base  The virtual address of the mapped I/O APIC.
 * @param value The value to write.
 */
static inline void
__IoApicWriteWindow(
    _In_ uintptr_t base,
    _In_ uint32_t  value)
{
    *(volatile uint32_t*)(base + IOAPIC_REGISTER_WINDOW) = value;
}

#endif //!__VALI_X86_IOAPIC_REGISTERS_H__
