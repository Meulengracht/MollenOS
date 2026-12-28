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
 * Internal interface for refreshing the per-core TSS I/O permission map on
 * user mode general protection faults.
 */

#ifndef __VALI_X86_EXCEPTIONS_TSS_H__
#define __VALI_X86_EXCEPTIONS_TSS_H__

#include <arch/x86/arch.h>
#include <os/context.h>
#include <stdbool.h>

/**
 * @brief Copies the I/O permission map of a memory space into the TSS of the
 * current core when a user mode general protection fault finds the two maps
 * different. Called with interrupts disabled from the fault handler.
 *
 * @param context   Interrupted context. Only user mode faults are handled.
 * @param coreBlock Platform block of the current core.
 * @param ioMap     I/O permission map of the faulting thread's memory space,
 *                  or NULL if it has none.
 * @return true if the map was copied and the instruction should run again,
 *         false if the fault should follow normal exception handling.
 */
bool
TssUpdateOnFault(
    _In_ Context_t*              context,
    _In_ PlatformCpuCoreBlock_t* coreBlock,
    _In_ uint8_t*                ioMap);

#endif //!__VALI_X86_EXCEPTIONS_TSS_H__
