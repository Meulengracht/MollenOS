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

#ifndef __VALI_AARCH64_ABI_H__
#define __VALI_AARCH64_ABI_H__

// Shared C/assembly constants must not use C types or integer suffixes.
// Exception frames contain x0-x30 followed by the saved stack/system state.
#define ARM64_CONTEXT_SIZE        304
#define ARM64_CONTEXT_LR          240
#define ARM64_CONTEXT_SP          248
#define ARM64_CONTEXT_PC          256
#define ARM64_CONTEXT_PSTATE      264
#define ARM64_CONTEXT_USER_SP     272
#define ARM64_CONTEXT_RESERVED    280
#define ARM64_CONTEXT_FAULT       288
#define ARM64_CONTEXT_SYNDROME    296

// TPIDR_EL1 points to Arm64CpuLocal. This field supplies the IRQ dispatch stack.
#define ARM64_LOCAL_INTERRUPT_STACK 152

// FP storage holds 32 128-bit SIMD registers, then 64-bit FPCR/FPSR slots.
#define ARM64_FP_CONTROL          512
#define ARM64_FP_STATUS           520
#define ARM64_FP_STATE_SIZE       528

// The secondary descriptor carries the CPU affinity, stack, translation controls,
// logical ID and GIC version. Assembly checks Ready before using it, and C
// assertions check that both use the same layout.
#define ARM64_SECONDARY_STATE_SIZE 128
#define ARM64_SECONDARY_STACK      8
#define ARM64_SECONDARY_TABLES     16
#define ARM64_SECONDARY_CONTROLS   32
#define ARM64_SECONDARY_ID         48
#define ARM64_SECONDARY_READY      56
#define ARM64_SECONDARY_GIC        64
#define ARM64_SECONDARY_SLOTS      256

// MPIDR affinity is assembled from Aff0-2 in bits 23:0 and Aff3 in bits 39:32.
#define ARM64_AFFINITY_LOW         0xffffff
#define ARM64_AFFINITY_HIGH        0xff
#define ARM64_AFFINITY_HIGH_SHIFT  32

// VBAR_EL1 needs 2 KiB alignment. Each 128-byte vector slot starts with a branch.
#define ARM64_VECTOR_ALIGN         11
#define ARM64_VECTOR_PADDING       124

// DAIFSet immediate 1111 masks debug, SError, IRQ and FIQ. Immediate 0010
// changes only IRQ masking. CPACR.FPEN=11 permits FP/SIMD at EL0 and EL1.
#define ARM64_DAIF_ALL             15
#define ARM64_DAIF_IRQ             2
#define ARM64_CPACR_FP_ENABLE      0x300000

// ESR.EC identifies SVC. PSTATE.M selects EL0t (0) or EL1h (5).
#define ARM64_ESR_CLASS_SHIFT      26
#define ARM64_EC_SVC               0x15
#define ARM64_SVC_YIELD            1
#define ARM64_PSTATE_MODE_MASK     0xf
#define ARM64_PSTATE_EL0T          0
#define ARM64_PSTATE_EL1H          5

// CurrentEL encodes the exception level in bits [3:2]. HCR.RW selects AArch64
// EL1. CNTHCTL bits 0/1 grant EL1 physical counter/timer access when E2H=0.
#define ARM64_CURRENT_EL1          4
#define ARM64_CURRENT_EL2          8
#define ARM64_HCR_AARCH64          0x80000000
#define ARM64_CNTHCTL_PHYSICAL     3

// SCTLR_EL1 value every CPU starts EL1 with, whether it was entered at EL1 or
// at EL2, and whatever firmware left there. It is 0x30d00800, with the MMU and
// caches off (M[0], C[2] and I[12] clear). The UEFI loader's trampoline uses
// it too. The bits that are set:
//   EOS[11], TSCXT[20], EIS[22], nTLSMD[28] and LSMAOE[29] are RES1 in
//   Armv8.0. On later CPUs, setting them keeps the Armv8.0 behaviour:
//   exception entry and return synchronize context, EL0 access to SCXTNUM
//   traps, and load/store multiple keeps its ordering.
//   SPAN[23] leaves PSTATE.PAN unchanged on an exception to EL1. The kernel
//   copies user memory with ordinary loads and stores, so PAN must stay off.
// All other bits are zero. That gives little-endian data at EL1 and EL0, no
// write-implies-execute-never (WXN), no alignment checks (A, SA, SA0), no
// pointer authentication, MTE, BTI or other optional features, and EL0
// traps for cache maintenance, CTR_EL0, DC ZVA, WFI and WFE. Bits that were
// RES1 or RES0 in older versions are written with their reset meaning.
#define ARM64_SCTLR_BASE_LOW       0x0800
#define ARM64_SCTLR_BASE_HIGH      0x30d0

// End (exclusive) of identity-mapped RAM. The kernel reaches physical memory
// through an identity map in TTBR0 that stops here, at 64 TiB (2^46), where
// the user address space layout starts (MEMORY_LOCATION_RING3_CODE in
// arch.h). memory.c checks with static asserts that the value is a multiple
// of 2 MiB, at or below MEMORY_LOCATION_RING3_CODE and within what a page
// table entry can hold. The kernel rejects a memory map with RAM that ends
// above it, and the UEFI loader puts everything the kernel reads after the
// handoff below it. Host tests may set another value before including this
// header, for example when they use host addresses as physical addresses.
#ifndef ARM64_BOOT_IDENTITY_LIMIT
#define ARM64_BOOT_IDENTITY_LIMIT  0x400000000000
#endif

// EL2 startup returns to EL1h with all asynchronous exceptions masked in SPSR.
#define ARM64_SPSR_MASKED_EL1H     0x3c5

// These SCTLR bits enable the MMU, data cache and instruction cache at EL1.
#define ARM64_SCTLR_MMU               (1 << 0)
#define ARM64_SCTLR_DATA_CACHE        (1 << 2)
#define ARM64_SCTLR_INSTRUCTION_CACHE (1 << 12)

// ID_AA64ISAR2.MOPS=1 supplies memory operations. ID_AA64MMFR1.HCX describes
// HCRX availability. HCRX.MSCEn permits MOPS below EL2.
#define ARM64_ISAR2_MOPS_SHIFT     16
#define ARM64_ISAR2_MOPS_SUPPORTED 1
#define ARM64_FEATURE_FIELD_BITS   4
#define ARM64_MMFR1_HCX_SHIFT      40
#define ARM64_HCRX_MOPS_ENABLE     0x800

#endif //!__VALI_AARCH64_ABI_H__
