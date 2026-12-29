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
 * x86 Internal Layout Constants
 * - Memory map addresses, physical masks, interrupt vectors, CPU flags, and
 *   extended-state group bits shared across x86 kernel modules.
 */

#ifndef __VALI_X86_LAYOUT_H__
#define __VALI_X86_LAYOUT_H__

#include <arch/x86/arch.h>

#define X86_CPU_FLAG_INVARIANT_TSC 0x1
#define X86_CPU_FLAG_SMEP          0x2 // The boot core has turned SMEP on (CpuSmepInitialize)

// XCR0 control register bits for XSAVE register groups.
#define X86_STATE_GROUP_X87        0x1
#define X86_STATE_GROUP_SSE        0x2
#define X86_STATE_GROUP_AVX        0x4 // Upper halves of the YMM registers

#ifndef GDT_IOMAP_SIZE
#define GDT_IOMAP_SIZE ((0xFFFF / 8) + 1)
#endif

#if defined(i386) || defined(__i386__)
/**
 * x86-32 Memory Layout
 * 0x0        -> 0x100000   BIOS / reserved
 * 0x100000   -> 0x200000   Kernel identity mapping (1 MiB)
 * 0x400000   -> 0x401000   Kernel TLS (4 KiB)
 * 0x10000000 -> 0x20000000 Global access memory (256 MiB)
 * 0x20000000 -> 0xF0000000 Application memory space
 * 0xF0000000 -> 0xFF000000 Thread-specific storage
 * 0xFF000000 -> 0xFFFFFFFF Thread-specific stack
 */
#define MEMORY_LOCATION_KERNEL             0x100000UL
#define MEMORY_LOCATION_TLS_START          0x400000UL
#define MEMORY_LOCATION_SHARED_START       0x10000000UL
#define MEMORY_LOCATION_SHARED_END         0x20000000UL
#define MEMORY_SEGMENT_RING0_LIMIT         0xFFFFFFFFUL

#define MEMORY_LOCATION_RING3_CODE         0x20000000UL
#define MEMORY_LOCATION_RING3_CODE_END     0x30000000UL
#define MEMORY_LOCATION_RING3_HEAP         0x30000000UL
#define MEMORY_LOCATION_RING3_HEAP_END     0xF0000000UL

#define MEMORY_LOCATION_RING3_THREAD_START 0xFF000000UL
#define MEMORY_LOCATION_RING3_THREAD_END   0xFFFFFFFFUL
#define MEMORY_SEGMENT_RING3_LIMIT         0xFFFFFFFFUL

#define MEMORY_SEGMENT_TLS_BASE            MEMORY_LOCATION_RING3_THREAD_START
#define MEMORY_SEGMENT_TLS_SIZE            0x00001000UL
#elif defined(amd64) || defined(__amd64__) || defined(__x86_64__)
/**
 * x86-64 Memory Layout
 * 0x0                -> 0x100000           BIOS / reserved
 * 0x100000           -> 0x200000           Kernel identity mapping (PML4[0]-PDP[0])
 * 0x10000000         -> 0x20000000         Kernel data (256 MiB, PML4[0]-PDP[0])
 * 0x40000000         -> 0x40001000         Kernel TLS (4 KiB, PML4[0]-PDP[1])
 * 0x8000000000       -> 0xFFFFFF0000000000 Application memory space (PML4[1])
 * 0xFFFFFFFF00000000 -> 0xFFFFFFFFFFFFFFFF Thread-specific region (PML4[511])
 */
#define MEMORY_LOCATION_KERNEL             0x100000ULL
#define MEMORY_LOCATION_SHARED_START       0x10000000ULL
#define MEMORY_LOCATION_SHARED_END         0x20000000ULL
#define MEMORY_LOCATION_TLS_START          0x40000000ULL

#define MEMORY_LOCATION_RING3_CODE         0x8000000000ULL
#define MEMORY_LOCATION_RING3_CODE_END     0x8100000000ULL
#define MEMORY_LOCATION_RING3_HEAP         0x8100000000ULL
#define MEMORY_LOCATION_RING3_HEAP_END     0x8200000000ULL

#define MEMORY_LOCATION_RING3_THREAD_START 0xFFFFFFFF00000000ULL
#define MEMORY_LOCATION_RING3_THREAD_END   0xFFFFFFFFFFFFFFFFULL

#define MEMORY_SEGMENT_GS_USER_BASE        MEMORY_LOCATION_RING3_THREAD_START
#else
#error "Either i386 or amd64 must be defined for the x86 arch"
#endif

#define MEMORY_MASK_BIOS        0xFFFFF            // Below 1 MiB
#define MEMORY_MASK_ISA         0xFFFFFF           // Below 16 MiB
#define MEMORY_MASK_2GB         0x7FFFFFFF         // Below 2 GiB
#define MEMORY_MASK_32BIT       0xFFFFFFFF         // Below 4 GiB
#define MEMORY_MASK_64BIT       0xFFFFFFFFFFFFFFFF // Full 64-bit

// Task priorities stay below 0x60 so no vector here is masked by a thread.
// Fixed software interrupt vectors (0x60..0x63). 0x64..0x7F are unused.
#define INTERRUPT_SYSCALL       0x60
#define INTERRUPT_SCHEDULER     0x61
#define INTERRUPT_LVTERROR      0x62
#define INTERRUPT_SPURIOUS      0x63

// Hardware interrupt vectors (0x80..0xDF), one per line from line 0 up.
// PIC lines and I/O APIC pins share this range.
#define INTERRUPT_PHYSICAL_BASE 0x80
#define INTERRUPT_PHYSICAL_END  0xE0

// Software interrupts without a fixed vector, and messages (0xE0..0xEF).
#define INTERRUPT_SOFTWARE_BASE 0xE0
#define INTERRUPT_SOFTWARE_END  0xF0

_Static_assert(INTERRUPT_SOFTWARE_END <= MAX_SUPPORTED_INTERRUPTS,
    "MAX_SUPPORTED_INTERRUPTS must cover x86 interrupt vectors");

#endif //!__VALI_X86_LAYOUT_H__
