/**
 * Copyright, Philip Meulengracht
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
 */

#ifndef __VALI_ARM64_CACHE_H__
#define __VALI_ARM64_CACHE_H__

#include <os/osdefs.h>

/**
 * @brief Cleans and invalidates all data and unified caches of this CPU, and
 * its instruction cache.
 *
 * Must run at EL1 after the loader has validated CPU features at firmware
 * entry. Does not stop other CPUs or devices, so during a system-wide power
 * transition the caller must ensure nothing else modifies the memory.
 * Asynchronous exceptions are masked during the walk, and the previous mask and
 * CSSELR_EL1 are restored afterwards. Stack and data memory are not touched.
 */
__EXTERN void
Arm64FlushCpuCaches(void);

#endif //!__VALI_ARM64_CACHE_H__
