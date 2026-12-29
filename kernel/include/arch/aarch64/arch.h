/**
 * MollenOS
 *
 * Copyright 2018, Philip Meulengracht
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
 * AArch64 Architecture Header
 * - Defines only the types, macros, and inline helpers required by generic
 *   kernel code (see <arch/types.h>). Internal AArch64 layout constants live
 *   in <arm64/layout.h>.
 */

#ifndef __VALI_ARCH_AARCH64_H__
#define __VALI_ARCH_AARCH64_H__

#include <os/osdefs.h>
#include <os/context.h>

#define ARCHITECTURE_NAME      "aarch64"

// Address-space setup uses page arrays on the kernel stack. Leave room for
// those arrays, nested C calls, and the complete AArch64 exception frame.
#define ARCH_KERNEL_STACK_SIZE 0x8000

// Sparse interrupt table upper bound. RPi builds map GICv2 IDs, 32 Pi 4
// aggregate MSI messages (1024..1055), and 224 Broadcom L2 cascade lines
// (1056..1279). Generic builds map GICv3 IDs, extended SPIs (4096..5119), and
// 2048 LPI slots (8192..10239). arm64/layout.h asserts these match.
#if defined(__OSCONFIG_RPI)
#define MAX_SUPPORTED_INTERRUPTS 1280
#else
#define MAX_SUPPORTED_INTERRUPTS 10240
#endif

/**
 * @brief Spin-wait hint emitted in busy-wait loops on AArch64.
 */
static inline void
ArchProcessorPause(void)
{
    __asm__ volatile("yield" ::: "memory");
}

typedef struct ArchCpuBlock {
    // CPU model and revision value read from MIDR_EL1.
    uint64_t Midr;
    // Timer ticks per second, used to measure time and set timer intervals.
    uint64_t CounterFrequency;
} ArchCpuBlock_t;

struct Arm64GicCore {
    // GICv2 target bit from ITARGETSR (distinct from MPIDR affinity).
    unsigned int Target;
    // Set once this CPU can receive interrupts.
    unsigned int Ready;
    // GICv3 redistributor physical address and mapped virtual address.
    uint64_t     RedistributorPhysical;
    uintptr_t    Redistributor;
};

typedef struct ArchCpuCoreBlock {
    // Hardware ID used to identify this core when starting it.
    uint64_t            Affinity;
    // Address where a core polls for its start instruction if using spin-table.
    uint64_t            ReleaseAddress;
    // Stack address for this core's startup code.
    uintptr_t           BootStack;
    // Selects how the system asks this core to start.
    unsigned int        EnableMethod;
    struct Arm64GicCore Gic;
} ArchCpuCoreBlock_t;

typedef struct ArchThreadBlock {
    // Saved floating-point state restored when this thread runs again.
    void*     MathBuffer;
    // Per-thread TLS address exposed to user programs when this thread runs.
    uintptr_t UserTls;
} ArchThreadBlock_t;

typedef struct ArchMemoryBlock {
    // Physical address of this memory space's TTBR0 tables.
    uintptr_t TablePhysical;
    // Physical address of the shared kernel TTBR1 tables.
    uintptr_t KernelTablePhysical;
} ArchMemoryBlock_t;

#endif //!__VALI_ARCH_AARCH64_H__
