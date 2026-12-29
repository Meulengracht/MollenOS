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
 *
 * Architecture Types Selector
 * - Includes the active target's arch.h contract header.
 *
 * Each target header (<arch/<target>/arch.h>) must define:
 * - Structures:
 *   - ArchCpuBlock_t     : per-processor architecture state
 *   - ArchCpuCoreBlock_t : per-core architecture state
 *   - ArchThreadBlock_t  : per-thread architecture state
 *   - ArchMemoryBlock_t  : per-memory-space architecture state
 * - Macros:
 *   - ARCHITECTURE_NAME        : short printable architecture name
 *   - MAX_SUPPORTED_INTERRUPTS : upper bound on interrupt table indexes
 *   - ARCH_KERNEL_STACK_SIZE   : kernel stack size in bytes for a thread
 * - Inline helpers:
 *   - ArchProcessorPause(void) : hint used in spin-wait loops
 */

#ifndef __VALI_ARCH_TYPES_H__
#define __VALI_ARCH_TYPES_H__

#include <os/osdefs.h>

#if defined(__aarch64__)
#include <arch/aarch64/arch.h>
#elif defined(__i386__) || defined(__amd64__) || defined(__x86_64__)
#include <arch/x86/arch.h>
#else
#error "arch/types.h: current VALI_ARCH is unrecognized or unimplemented"
#endif

#endif //!__VALI_ARCH_TYPES_H__
