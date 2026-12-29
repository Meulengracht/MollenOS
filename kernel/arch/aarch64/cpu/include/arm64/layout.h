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
 * AArch64 Internal Layout Constants
 * - Memory layout addresses, page size, CPU limit, MPIDR mask, and interrupt
 *   table ranges shared across AArch64 kernel modules.
 */

#ifndef __VALI_ARM64_LAYOUT_H__
#define __VALI_ARM64_LAYOUT_H__

#include <arch/aarch64/arch.h>

// Physical GIC IDs occupy 0..1019. 1020..1023 are reserved hardware responses.
#define INTERRUPT_PHYSICAL_BASE     32
#define INTERRUPT_PHYSICAL_END      1020

// Extended SPIs (GICv3.1+): numbered from 4096, up to 1024 entries.
#define INTERRUPT_EXTENDED_SPI_BASE 4096

// LPIs (GICv3 ITS message interrupts): numbered from 8192.
#define INTERRUPT_LPI_BASE          8192

// Sparse interrupt table ranges.
// RPi builds use GICv2 with no extended SPIs or LPIs. Indexes above 1023 hold
// Pi 4 aggregate MSI messages and Broadcom L2 cascade lines (ending at 1280).
// Generic builds map up to 2048 LPI slots starting at INTERRUPT_LPI_BASE.
#if defined(__OSCONFIG_RPI)
#define INTERRUPT_EXTENDED_SPI_MAX_COUNT 0
#define INTERRUPT_LPI_SLOT_COUNT         0
#define INTERRUPT_MESSAGE_BASE           1024
#define INTERRUPT_CASCADE_BASE           (INTERRUPT_MESSAGE_BASE + 32)
#define INTERRUPT_CASCADE_SLOT_COUNT     224
_Static_assert(MAX_SUPPORTED_INTERRUPTS == (INTERRUPT_CASCADE_BASE + INTERRUPT_CASCADE_SLOT_COUNT),
    "MAX_SUPPORTED_INTERRUPTS mismatch for RPi build");
#else
#define INTERRUPT_EXTENDED_SPI_MAX_COUNT 1024
#define INTERRUPT_LPI_SLOT_COUNT         2048
_Static_assert(MAX_SUPPORTED_INTERRUPTS == (INTERRUPT_LPI_BASE + INTERRUPT_LPI_SLOT_COUNT),
    "MAX_SUPPORTED_INTERRUPTS mismatch for generic AArch64 build");
#endif

// Page size and maximum supported CPU count on AArch64.
#define ARM64_PAGE_SIZE 4096
#define ARM64_CPU_COUNT 256

// TTBR0 holds the privileged boot identity window and user mappings.
// TTBR1 holds shared kernel allocations. The final TTBR0 L0 slot is private
// to each thread for context and TLS mappings.
#define MEMORY_LOCATION_SHARED_START       0xffff800000000000ULL
#define MEMORY_LOCATION_SHARED_END         0xffff800040000000ULL
#define MEMORY_LOCATION_RING3_CODE         0x400000000000ULL
#define MEMORY_LOCATION_RING3_CODE_END     0x400100000000ULL
#define MEMORY_LOCATION_RING3_HEAP         0x400100000000ULL
#define MEMORY_LOCATION_RING3_HEAP_END     0x400200000000ULL
#define MEMORY_LOCATION_RING3_THREAD_START 0x0000ff8000000000ULL
#define MEMORY_LOCATION_RING3_THREAD_END   0x0000ff8100000000ULL

// Software-generated interrupts (SGIs 0..15) are private to the kernel and
// below the PPI/SPI range.
#define INTERRUPT_SOFTWARE_BASE 0
#define INTERRUPT_SOFTWARE_END  16
#define INTERRUPT_SYSCALL       0
#define INTERRUPT_SCHEDULER     1

// Affinity mask for extracting routing fields from MPIDR_EL1.
#define ARM64_MPIDR_AFFINITY_MASK 0xff00ffffffULL

#endif //!__VALI_ARM64_LAYOUT_H__
