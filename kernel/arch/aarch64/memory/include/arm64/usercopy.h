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
 *
 * Copies between kernel memory and the memory of a program on AArch64.
 */

#ifndef __ARM64_USERCOPY_H__
#define __ARM64_USERCOPY_H__

#include <os/context.h>
#include <os/osdefs.h>
#include <stdbool.h>

/**
 * @brief Handles a data abort of a copy routine (usercopy.S) on the memory of a program.
 * Either the page can be used now, and the access is repeated, or the routine is made to
 * return an error.
 *
 * @param context Registers of the interrupted kernel code, with the syndrome and the address of
 *                the abort. Pc is changed when the copy has to end.
 * @return true when the interrupted code can go on. false when the abort has nothing to do with
 *         a copy, or when it came from the kernel side of one. Nothing was done then.
 */
bool
Arm64UserCopyHandleFault(
    _InOut_ Context_t* context);

#endif //!__ARM64_USERCOPY_H__
