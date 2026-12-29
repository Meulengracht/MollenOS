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
 * x86 Architecture Header
 * - Defines only the types, macros, and inline helpers required by generic
 *   kernel code (see <arch/types.h>). Internal x86 layout constants live in
 *   <x86/layout.h>.
 */

#ifndef __VALI_ARCH_X86_H__
#define __VALI_ARCH_X86_H__

#include <os/osdefs.h>
#include <os/context.h>

#if defined(i386) || defined(__i386__)
#define ARCHITECTURE_NAME        "x86-32"
// The frames of i386 are smaller, as its registers have half the size.
#define ARCH_KERNEL_STACK_SIZE   0x4000
#elif defined(amd64) || defined(__amd64__) || defined(__x86_64__)
#define ARCHITECTURE_NAME        "x86-64"
// A page fault and an interrupt run on the stack of the thread, on top of the
// system call. Deepest paths take 9.5 KiB, 6.1 KiB, and 5.2 KiB
// (testing/x86_stack_depth_test.py), so 16 KiB is not enough.
#define ARCH_KERNEL_STACK_SIZE   0x8000
#else
#error "Either i386 or amd64 must be defined for the x86 arch"
#endif

#define MAX_SUPPORTED_INTERRUPTS 256

/**
 * @brief Spin-wait hint emitted in busy-wait loops on x86.
 */
static inline void
ArchProcessorPause(void)
{
    __asm__ volatile("pause" ::: "memory");
}

/**
 * @brief Instructions used to save and load floating-point and vector registers.
 * FXSAVE covers x87 and SSE registers. XSAVE covers a chosen set of register
 * groups, including AVX when supported.
 */
enum X86StateSaveMethod {
    X86_STATE_SAVE_FXSAVE,
    X86_STATE_SAVE_XSAVE
};

/**
 * @brief Describes how thread floating-point and vector registers are saved.
 * Written once by the boot core in X86ExtendedStateInitialize before any thread
 * exists. All cores read it.
 */
typedef struct X86ExtendedState {
    enum X86StateSaveMethod Method;
    uint32_t                Groups;
    uint32_t                AreaSize;
} X86ExtendedState_t;

typedef struct ArchCpuBlock {
    uint32_t           MaxLevel;
    uint32_t           MaxLevelExtended;
    uint32_t           EcxFeatures;
    uint32_t           EdxFeatures;
    uint32_t           Flags;
    uint32_t           CacheLineSize;
    X86ExtendedState_t ExtendedState;
} ArchCpuBlock_t;

typedef struct ArchCpuCoreBlock {
    void*     Tss;
    // Kernel address where ArchMmuZeroFrame maps a page while zeroing it.
    // 0 until X86ZeroingPageCreate has run for the core.
    uintptr_t ZeroingPage;
} ArchCpuCoreBlock_t;

typedef struct ArchThreadBlock {
    unsigned int Flags;
    void*        MathBuffer;
} ArchThreadBlock_t;

typedef struct ArchMemoryBlock {
    uintptr_t Cr3PhysicalAddress;
    uintptr_t Cr3VirtualAddress;
    void*     TssIoMap;
} ArchMemoryBlock_t;

#endif //!__VALI_ARCH_X86_H__
