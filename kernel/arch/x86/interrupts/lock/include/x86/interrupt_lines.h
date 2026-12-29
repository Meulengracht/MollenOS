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
 * Conversions between x86 interrupt line numbers (ISA IRQ or GSI) and
 * interrupt table indexes (CPU vector numbers).
 */

#ifndef __VALI_X86_INTERRUPT_LINES_H__
#define __VALI_X86_INTERRUPT_LINES_H__

#include <x86/layout.h>
#include <arch/x86/arch.h>
#include <os/osdefs.h>
#include <os/types/interrupt.h>

/**
 * @brief Gives the interrupt table index of a line, which is also the vector the
 * line uses.
 *
 * Lines and table indexes are different numbers on x86: line 0 has table index
 * INTERRUPT_PHYSICAL_BASE. Only the lines below INTERRUPT_PHYSICAL_END have one.
 * The indexes after them belong to software interrupts.
 *
 * @param line The line, which is an ISA IRQ or a GSI.
 * @return The table index, or INTERRUPT_NONE if the line has none.
 */
static inline int
X86InterruptLineToTableIndex(
    _In_ int line)
{
    if (line < 0 || line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {
        return INTERRUPT_NONE;
    }
    return INTERRUPT_PHYSICAL_BASE + line;
}

/**
 * @brief Gives the line of an interrupt table index. The opposite of
 * X86InterruptLineToTableIndex.
 *
 * @param tableIndex The interrupt table index, which is also the vector.
 * @return The line, which is an ISA IRQ or a GSI, or INTERRUPT_NONE if the index
 *         belongs to no line, for example the index of a software interrupt.
 */
static inline int
X86InterruptTableIndexToLine(
    _In_ uint32_t tableIndex)
{
    if (tableIndex < INTERRUPT_PHYSICAL_BASE || tableIndex >= INTERRUPT_PHYSICAL_END) {
        return INTERRUPT_NONE;
    }
    return (int)(tableIndex - INTERRUPT_PHYSICAL_BASE);
}

#endif //!__VALI_X86_INTERRUPT_LINES_H__
