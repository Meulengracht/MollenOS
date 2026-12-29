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
 */

#ifndef __VALI_ARM64_CPU_H__
#define __VALI_ARM64_CPU_H__

#include <arm64/layout.h>
#include <arch/aarch64/arch.h>
#include <arm64/abi.h>
#include <os/osdefs.h>

// DAIF.I masks IRQ delivery. DAIFSet/DAIFClr encode that bit as immediate 2.
#define ARM64_DAIF_IRQ_MASK           (1U << 7)

// CTR_EL0 line-size fields encode log2(words). A word contains four bytes.
#define ARM64_CTR_DATA_SHIFT          16U
#define ARM64_FEATURE_FIELD_MASK      0xfU
#define ARM64_CACHE_WORD_SIZE         4UL

// CTR_EL0 also tells what a CPU needs before it can run code that was just
// written. L1Ip[15:14] is the policy of the instruction cache. 0b11 (PIPT)
// means that the cache finds a line by its physical address, so removing a line
// through any address of a frame removes it for all of them. Any other policy
// may keep one frame under several addresses. IDC[28] is set when written data
// needs no clean before an instruction fetch can see it. DIC[29] is set when
// the instruction cache needs no invalidation.
#define ARM64_CTR_INSTRUCTION_POLICY  (3ULL << 14)
#define ARM64_CTR_POLICY_PIPT         (3ULL << 14)
#define ARM64_CTR_IDC                 (1ULL << 28)
#define ARM64_CTR_DIC                 (1ULL << 29)

/**
 * @brief Gives the kernel address where the CPU reaches a byte of RAM.
 *
 * For arch code that must touch RAM by its physical address, such as cache
 * maintenance, which works on virtual addresses, or the device pool. The
 * address is the physical address itself: the boot map identity maps all RAM,
 * and Arm64ValidateBootMemory rejects RAM that ends above the identity window.
 * The identity window is in every address space once
 * Arm64BootMemoryInitialize has enabled translation.
 *
 * Not for shared kernel code. There a physical address is never a pointer,
 * and memory is mapped (for example with MemorySpaceMap) before it is used,
 * as other architectures do not identity map RAM.
 *
 * @param physical Physical address of a byte of RAM.
 * @return The kernel virtual address of that byte.
 */
static inline uintptr_t
Arm64RamKernelAddress(
    _In_ uint64_t physical)
{
    return (uintptr_t)physical;
}

// ESR_EL1.EC[31:26] selects the exception class. ISS[24:0] carries details.
#define ARM64_ESR_SYNDROME_MASK           0x1ffffffU
#define ARM64_EC_UNKNOWN                  0x00U
#define ARM64_EC_FP_ACCESS                0x07U
#define ARM64_EC_INSTRUCTION_ABORT_USER   0x20U
#define ARM64_EC_INSTRUCTION_ABORT_KERNEL 0x21U
#define ARM64_EC_DATA_ABORT_USER          0x24U
#define ARM64_EC_DATA_ABORT_KERNEL        0x25U
#define ARM64_EC_MOPS                     0x27U
#define ARM64_EC_FP_EXCEPTION             0x2cU
#define ARM64_EC_BREAKPOINT               0x30U
#define ARM64_EC_SOFTWARE_STEP            0x32U
#define ARM64_EC_BRK                      0x3cU

// Abort FSC[5:2]=0001 identifies translation faults at any table level.
// FSC[5:2]=0011 identifies permission faults. Data-abort WnR[6] distinguishes writes from
// reads. FnV[10] says that FAR_EL1 does not hold the address, which only a bus error can set.
#define ARM64_ABORT_KIND_MASK         0x3cU
#define ARM64_ABORT_TRANSLATION       4U
#define ARM64_ABORT_PERMISSION        12U
#define ARM64_ABORT_WRITE             (1U << 6)
#define ARM64_ABORT_NO_ADDRESS        (1U << 10)

// SVC ISS[15:0] is the immediate. These values form the kernel's SVC ABI.
#define ARM64_SVC_IMMEDIATE_MASK      0xffffU
#define ARM64_SVC_SYSCALL             0U
#define ARM64_SVC_SIGNAL_RETURN       2U

// MOPS ISS register operands are five-bit fields. Encoding 31 is outside
// Context.X. SET uses its source field as a value rather than a saved pointer.
#define ARM64_MOPS_REGISTER_MASK      31U
#define ARM64_MOPS_DESTINATION_SHIFT  10U
#define ARM64_MOPS_SOURCE_SHIFT       5U
#define ARM64_MOPS_SET                (1ULL << 24)
#define ARM64_MOPS_EPILOGUE           (1ULL << 18)
#define ARM64_MOPS_OPTION_SHIFT       16U
#define ARM64_MOPS_WRONG_OPTION_SHIFT 17U

// PSTATE.M selects EL0t or EL1h. Signal return keeps only arithmetic NZCV
// flags, never privileged execution or interrupt-mask state. N marks MOPS
// Option B backward copies. Bit 63 marks a negative remaining size in Option A.
#define ARM64_PSTATE_NZCV             0xf0000000ULL
#define ARM64_PSTATE_NEGATIVE         (1ULL << 31)
#define ARM64_PSTATE_IRQ_MASKED       (1ULL << 7)
#define ARM64_SIGN_BIT                (1ULL << 63)

// AArch64 instructions occupy four bytes. Stacks and frame records are 16-byte aligned.
#define ARM64_INSTRUCTION_SIZE        4U
#define ARM64_STACK_ALIGNMENT         16U

// The per-core IRQ dispatch stack stays allocated when a thread is destroyed.
// The smaller secondary stack is used only while that core enters shared startup.
#define ARM64_INTERRUPT_STACK_SIZE    32768U
#define ARM64_SECONDARY_STACK_SIZE    16384U

// CPU feature fields: AdvSIMD is a signed nibble. FPEN must permit both ELs.
#define ARM64_PFR0_SIMD_SHIFT         20U
#define ARM64_PFR0_SIMD_SIGN_BIT      8U
#define ARM64_CPACR_FP_MASK           ARM64_CPACR_FP_ENABLE
#define ARM64_SCTLR_MOPS_ENABLE       (1ULL << 33)

// AAPCS64 x18 is platform TLS, x29 is the frame pointer, x30 is the return
// address. A frame record is a saved frame pointer followed by a saved LR.
#define ARM64_REGISTER_TLS            18U
#define ARM64_REGISTER_FRAME          29U
#define ARM64_REGISTER_LR             30U
#define ARM64_FRAME_RECORD_SIZE       16U

// The first 16 privileged TLS slots are reserved by the kernel's TLS ABI.
#define ARM64_TLS_RESERVED_SLOTS      16U

// System register, relax and cache maintenance helpers. Host tests define these
// before including this header so polling, register and cache code can run
// against a software model. ARM64_CACHE_LINE applies the named instruction to
// the line that holds an address. ARM64_CACHE_STEP issues a named instruction
// without an operand: a barrier, or an invalidation of a whole cache.
#ifndef ARM64_READ_SYSTEM
#define ARM64_READ_SYSTEM(name, value)  __asm__ volatile("mrs %0, " #name : "=r"(value))
#endif
#ifndef ARM64_WRITE_SYSTEM
#define ARM64_WRITE_SYSTEM(name, value) __asm__ volatile("msr " #name ", %0" :: "r"((uint64_t)(value)) : "memory")
#endif
#ifndef ARM64_RELAX
#define ARM64_RELAX()                   __asm__ volatile("yield" ::: "memory")
#endif
#ifndef ARM64_CACHE_LINE
#define ARM64_CACHE_LINE(name, address) __asm__ volatile(name ", %0" :: "r"((uint64_t)(address)) : "memory")
#endif
#ifndef ARM64_CACHE_STEP
#define ARM64_CACHE_STEP(name)          __asm__ volatile(name ::: "memory")
#endif

// How far a CPU has come in joining the kernel. The boot CPU and the starting
// CPU both change it, so a change away from Arm64CpuStartupWaiting must use
// compare-and-swap. Only one of the two CPUs can then decide the outcome.
// A CPU in NotStarted, TimedOut or Failed never runs kernel or user code.
enum Arm64CpuStartup {
    // Never released. Zero, so every unused slot starts in this state.
    Arm64CpuStartupNotStarted = 0,
    // Released by the boot CPU, which is still waiting for it to join.
    Arm64CpuStartupWaiting,
    // Entered the kernel in time and published its user CPU features.
    Arm64CpuStartupJoined,
    // The boot CPU stopped waiting. If the CPU arrives later, it turns
    // itself off instead of joining.
    Arm64CpuStartupTimedOut,
    // Firmware refused to start the CPU, or the CPU failed its own setup
    // and turned itself off.
    Arm64CpuStartupFailed
};

struct Arm64CpuLocal {
    uintptr_t                     Reserved[ARM64_TLS_RESERVED_SLOTS];
    uuid_t                        Id;
    uint64_t                      LastTimerTick;
    uint32_t                      InterruptToken;
    _Atomic(unsigned int)         UserCpuFeatures;
    uintptr_t                     InterruptStackTop;
    _Atomic(enum Arm64CpuStartup) Startup;
};

extern struct Arm64CpuLocal g_arm64CpuLocals[ARM64_CPU_COUNT];

/**
 * @brief Sets up kernel-local storage and user CPU features for the current CPU.
 *
 * Installs this CPU's kernel-local pointer in TPIDR_EL1 and prepares its
 * interrupt-handling stack. Detects supported instructions, applies the
 * required execution controls, and then publishes the features user programs
 * may use. Also adds this CPU's cache properties to the ones Arm64CodeSyncRange
 * and Arm64CodeSyncFinish use. Call on each CPU before its interrupt or
 * scheduling paths run, and on the boot CPU (ID 0) before any other CPU.
 *
 * @param coreId Kernel-assigned ID of the current CPU, less than ARM64_CPU_COUNT.
 *               This selects its storage slot, not a hardware affinity value.
 */
__EXTERN void
Arm64InitializeLocal(
    _In_ unsigned int coreId);

/**
 * @brief Does the part of a code sync that works on one range of memory.
 *
 * A CPU fetches instructions through its instruction cache, which does not see
 * what is written to memory. After code was written, or before memory that held
 * something else is executed, the written data must leave the data cache and
 * the old instructions must leave the instruction cache.
 *
 * Call this for every range, then Arm64CodeSyncFinish once. No range is ready
 * to be executed before Arm64CodeSyncFinish has returned. The instructions
 * used reach the caches of all CPUs, so no interrupt is sent to them.
 *
 * @param address Kernel address of the first byte. Every page of the range
 *                must be mapped, or the kernel faults. Whole cache lines are
 *                handled, also at the ends of the range.
 * @param length Number of bytes. Nothing is done for zero.
 */
__EXTERN void
Arm64CodeSyncRange(
    _In_ uintptr_t address,
    _In_ size_t    length);

/**
 * @brief Completes a code sync after the last Arm64CodeSyncRange call.
 *
 * Invalidates the whole instruction cache of every CPU when a CPU may keep one
 * frame under several addresses. This happens here so it is done once, however
 * many ranges there were. Then waits until all CPUs have finished the work.
 */
__EXTERN void
Arm64CodeSyncFinish(void);

/**
 * @brief Saves the current CPU's SIMD and floating-point state for a thread.
 *
 * Stores all 32 SIMD registers, followed by the floating-point control and
 * status registers (FPCR and FPSR). Used when switching away from a thread so
 * another thread can use these registers without losing the saved values.
 * The CPU must already allow kernel access to these registers.
 *
 * @param buffer Writable storage of at least ARM64_FP_STATE_SIZE bytes (528 bytes).
 *               The caller must keep the buffer until the state is restored.
 */
__EXTERN void
Arm64SaveFp(
    _Out_ void* buffer);

/**
 * @brief Restores a thread's SIMD and floating-point state on the current CPU.
 *
 * Loads all 32 SIMD registers and the floating-point control and status
 * registers using the layout written by Arm64SaveFp. Used before resuming a
 * thread so it sees its own register values rather than the previous thread's.
 * The CPU must already allow kernel access to these registers.
 *
 * @param buffer Readable storage of at least ARM64_FP_STATE_SIZE bytes (528 bytes),
 *               containing saved state or the zeroed state of a new thread.
 */
__EXTERN void
Arm64RestoreFp(
    _In_ const void* buffer);

#endif //!__VALI_ARM64_CPU_H__
