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
 * MMU-500 register offsets, bitfields, and write-verification masks.
 * References: Arm IHI 0062D.c (SMMUv2 architecture, chapters 9, 11, and 17)
 * and Arm DDI 0517F (CoreLink MMU-500 TRM for ACR, ACTLR, and revisions).
 *
 * Register window layout:
 * - Page 0 (GR0, offset 0): Global controls, ID registers, global fault
 *   reporting, global TLB invalidation, and stream match/routing tables.
 * - Page 1 (GR1, offset 1 << PageShift): Per-bank configuration attributes
 *   and fault Stream ID syndrome registers.
 * - Context banks (ContextBase + index * PageSize): Per-bank translation
 *   controls, page-table root pointer, and bank fault registers.
 */

#ifndef __ARM_SMMU500_REGISTERS_H__
#define __ARM_SMMU500_REGISTERS_H__

#include <arm64/mmio.h>
#include <os/osdefs.h>

// Global Register Space 0 (GR0) offsets, relative to the unit's register base.
#define SMMU500_CR0                 0x000U // Global client configuration (fault, bypass, VMID rules).
#define SMMU500_ACR                 0x010U // MMU-500 auxiliary control (cache bypass and cache lock).
#define SMMU500_IDR0                0x020U // ID0: translation stages, stream matching, slot count, SID bits.
#define SMMU500_IDR1                0x024U // ID1: register page size, bank layout, total and stage-2 bank counts.
#define SMMU500_IDR2                0x028U // ID2: input/output address widths and supported page sizes.
#define SMMU500_IDR7                0x03CU // ID7: MMU-500 architecture and minor revision number.
#define SMMU500_GFAR                0x040U // Global Fault Address Register (64-bit).
#define SMMU500_GFSR                0x048U // Global Fault Status Register (write-1-to-clear).
#define SMMU500_GFSYNR0             0x050U // Global Fault Syndrome 0 (access and fault attributes).
#define SMMU500_GFSYNR1             0x054U // Global Fault Syndrome 1 (Stream ID and Substream ID).
#define SMMU500_GFSYNR2             0x058U // Global Fault Syndrome 2 (additional implementation syndrome).
#define SMMU500_TLBIVMID            0x064U // Invalidate stage-2 TLB entries for one VMID.
#define SMMU500_TLBIALLNSNH         0x068U // Invalidate all Non-secure non-Hyp TLB entries.
#define SMMU500_TLBGSYNC            0x070U // Trigger global TLB synchronization barrier.
#define SMMU500_TLBGSTATUS          0x074U // Global TLB synchronization status.
#define SMMU500_SYNC_ACTIVE         1U     // Bit 0 of TLBGSTATUS: 1 while global sync is in progress.

// Stream matching and routing tables in GR0 (one entry per hardware stream slot).
// SMR matches an incoming device Stream ID. S2CR routes matches to a context
// bank or marks the slot as faulting.
#define SMMU500_SMR(index)          (0x800U + 4U * (index))
#define SMMU500_S2CR(index)         (0xC00U + 4U * (index))

// Global Register Space 1 (GR1) offsets. Add (1 << PageShift) to reach GR1
// before applying these offsets.
#define SMMU500_CBAR(index)         (4U * (index))          // Context bank type (stage 2) and VMID.
#define SMMU500_CBFRSYNRA(index)    (0x400U + 4U * (index)) // Stream ID of the access behind a bank fault.
#define SMMU500_CBA2R(index)        (0x800U + 4U * (index)) // Context bank page-table format (AArch64 vs AArch32).

// Per-context-bank register offsets, relative to __SMMU500ContextBankOffset.
#define SMMU500_CB_SCTLR            0x000U // Bank system control (enable bit and fault behavior).
#define SMMU500_CB_ACTLR            0x004U // Bank auxiliary control (prefetch enable).
#define SMMU500_CB_TTBR0            0x020U // Translation Table Base Register 0 (64-bit root table PA).
#define SMMU500_CB_TCR              0x030U // Translation Control Register (address widths, walk depth, cacheability).
#define SMMU500_CB_FSR              0x058U // Bank Fault Status Register (write-1-to-clear).
#define SMMU500_CB_FAR              0x060U // Bank Fault Address Register (64-bit faulting IOVA).
#define SMMU500_CB_FSYNR0           0x068U // Bank Fault Syndrome 0 (access type, level, attributes).

// Capability bits read from IDR0 and IDR2 during probing.
#define SMMU500_IDR0_STAGE2         (1U << 29) // S2TS: controller supports stage-2 translation.
#define SMMU500_IDR0_MATCHING       (1U << 27) // SMS: controller supports stream-ID matching (SMR/S2CR).
#define SMMU500_IDR0_EXVMIDS        (1U << 15) // EXVMIDS: 16-bit extended VMIDs (unsupported).
#define SMMU500_IDR0_EXIDS          (1U << 8)  // EXIDS: 16-bit extended Stream IDs.
#define SMMU500_IDR0_CTTW           (1U << 14) // Coherent Translation Table Walk tie-off signal.
#define SMMU500_IDR2_GRANULE4K      (1U << 12) // PTF4KB: supports 4 KiB translation granules.

// Global control bits (CR0).
// CLIENTPD forces global bypass when set, so it stays 0. FAULTS enables global
// fault recording (GFRE and GCFGFRE). GFIE and GCFGFIE enable the matching
// global fault interrupts. EXIDENABLE switches SMR/S2CR to 16-bit Stream IDs.
// UNMATCHED_FAULT (USFCFG) forces unmatched Stream IDs to fault instead of
// bypassing. PRIVATE_VMID keeps VMIDs isolated per context bank.
// CR0_FIELDS masks the writable control bits checked after every write.
#define SMMU500_CR0_CLIENTPD        (1U << 0)
#define SMMU500_CR0_GFRE            (1U << 1)
#define SMMU500_CR0_GFIE            (1U << 2)
#define SMMU500_CR0_EXIDENABLE      (1U << 3)
#define SMMU500_CR0_GCFGFRE         (1U << 4)
#define SMMU500_CR0_GCFGFIE         (1U << 5)
#define SMMU500_CR0_FAULTS          (SMMU500_CR0_GFRE | SMMU500_CR0_GCFGFRE)
#define SMMU500_CR0_FAULT_IRQS      (SMMU500_CR0_GFIE | SMMU500_CR0_GCFGFIE)
#define SMMU500_CR0_UNMATCHED_FAULT (1U << 10)
#define SMMU500_CR0_PRIVATE_VMID    ((1U << 11) | (1U << 12))
#define SMMU500_CR0_FIELDS          (0x8000FC3FU)

// Auxiliary cache and prefetch controls cleared during unit startup.
#define SMMU500_ACR_CACHE_LOCK      (1U << 26) // Locks page-table cache lines (MMU-500 r2p0+).
#define SMMU500_ACR_BYPASS_CACHE    ((1U << 10) | (1U << 9) | (1U << 8)) // Forces cache bypass on TLB/PTW.
#define SMMU500_ACTLR_PREFETCH      (1U << 1)  // Enables speculative table prefetch in a context bank (CPRE).

// Stream match (SMR) and stream routing (S2CR) bits and verification masks.
// In standard 15-bit mode, SMR bit 31 is VALID, bits [30:16] are MASK, and bits
// [14:0] are ID (SMR_FIELDS skips bit 15). In extended 16-bit EXIDS mode, SMR
// bits [31:16] are MASK, bits [15:0] are ID, and VALID moves to S2CR bit 10.
// S2CR_FIELDS checks type, transient/cache hints, and CBNDX.
// S2CR_FAULT_FIELDS checks only the 2-bit routing TYPE field [17:16].
#define SMMU500_SMR_VALID               (1U << 31)
#define SMMU500_SMR_FIELDS              0xFFFF7FFFU
#define SMMU500_SMR_EXID_FIELDS         0xFFFFFFFFU
#define SMMU500_SMR_ID_MASK             0x7FFFU
#define SMMU500_SMR_MASK_SHIFT          16U
#define SMMU500_SMR_EXID_ID_MASK        0xFFFFU
#define SMMU500_S2CR_BANK_MASK          0xFFU
#define SMMU500_S2CR_EXIDVALID          (1U << 10)
#define SMMU500_S2CR_TYPE_SHIFT         16U
#define SMMU500_S2CR_TYPE_MASK          (3U << SMMU500_S2CR_TYPE_SHIFT)
#define SMMU500_S2CR_TYPE_TRANSLATE     0U
#define SMMU500_S2CR_TYPE_BYPASS        (1U << SMMU500_S2CR_TYPE_SHIFT)
#define SMMU500_S2CR_FAULT              (2U << SMMU500_S2CR_TYPE_SHIFT)
#define SMMU500_S2CR_FIELDS             0x030300FFU
#define SMMU500_S2CR_FAULT_FIELDS       SMMU500_S2CR_TYPE_MASK
#define SMMU500_S2CR_EXID_FIELDS        (SMMU500_S2CR_FIELDS | SMMU500_S2CR_EXIDVALID)
#define SMMU500_S2CR_EXID_FAULT_FIELDS  (SMMU500_S2CR_FAULT_FIELDS | SMMU500_S2CR_EXIDVALID)

// Context bank configuration bits and verification masks.
#define SMMU500_CBA2R_VA64              1U          // Select AArch64 64-bit translation table format.
#define SMMU500_CBAR_TYPE_SHIFT         16U
#define SMMU500_CBAR_TYPE_MASK          (3U << SMMU500_CBAR_TYPE_SHIFT)
#define SMMU500_CBAR_TYPE_STAGE2        0U
#define SMMU500_CBAR_TYPE_S1_S2_FAULT   (2U << SMMU500_CBAR_TYPE_SHIFT)
#define SMMU500_CBAR_VMID_MASK          0xFFU
#define SMMU500_CBAR_FIELDS             0x000300FFU // Checks TYPE [17:16] (0 = stage 2) and VMID [7:0].
#define SMMU500_CBA2R_FIELDS            1U          // Checks bit 0 (VA64).

// Context bank SCTLR: M (bit 0) enables translation, CFRE (bit 5) records
// context faults in CB_FSR, and CFIE (bit 6) raises the bank fault interrupt.
// CFCFG stays 0 so faults terminate DMA immediately instead of stalling.
#define SMMU500_SCTLR_ENABLE            1U
#define SMMU500_SCTLR_FAULTS            (1U << 5)
#define SMMU500_SCTLR_CFIE              (1U << 6)
#define SMMU500_SCTLR_FIELDS            0x1F1U

// Context bank stage-2 VTCR fields: write-back cacheable, outer-shareable
// page-table walks. VTCR_FIELDS masks writable geometry and attribute bits.
#define SMMU500_VTCR_CACHE_WB       ((1U << 8) | (1U << 10))
#define SMMU500_VTCR_OUTER_SHARED   (2U << 12)
#define SMMU500_VTCR_FIELDS         0x8007FFFFU

// Global fault status (GFSR) bits, from IHI 0062D.c section 9.6.15. GFSR
// records faults that no context bank can take, such as a Stream ID that no
// stream match slot accepts. Writing 1 to a bit clears it. Bit 7 (PF) exists
// only in the Secure copy of the register, so the Non-secure GFSR leaves it out.
#define SMMU500_GFSR_ICF            (1U << 0)  // Invalid context: the stream was routed to a fault or invalid bank.
#define SMMU500_GFSR_USF            (1U << 1)  // Unidentified stream: no stream match slot accepted the Stream ID.
#define SMMU500_GFSR_SMCF           (1U << 2)  // Stream match conflict: more than one slot accepted the Stream ID.
#define SMMU500_GFSR_UCBF           (1U << 3)  // Unimplemented context bank: a route names a missing bank.
#define SMMU500_GFSR_UCIF           (1U << 4)  // Unimplemented context interrupt.
#define SMMU500_GFSR_CAF            (1U << 5)  // Configuration access fault: a register access hit no register.
#define SMMU500_GFSR_EF             (1U << 6)  // External fault: the memory system aborted an access.
#define SMMU500_GFSR_UUT            (1U << 8)  // Unsupported upstream transaction sent by a device.
#define SMMU500_GFSR_MULTI          (1U << 31) // Another fault arrived while GFSR was nonzero. Its details are lost.

// Global fault syndrome fields. GFSYNR0 describes the access, and GFSYNR1
// carries the Stream ID of the device that sent it.
#define SMMU500_GFSYNR0_WRITE       (1U << 1)  // WNR: 1 for a write, 0 for a read.
#define SMMU500_GFSYNR1_SID         0xFFFFU    // StreamID [15:0].

// Context bank fault status (CB_FSR) bits, from IHI 0062D.c section 16.5.9.
// Each context bank translates for one address space. Its FSR holds the first
// fault seen since software last cleared it, and CB_FAR, CB_FSYNR0 and
// CBFRSYNRA hold that fault's details. Writing 1 to a bit clears it. SS and
// FORMAT are read-only. SS is cleared only by a write to CB_RESUME.
#define SMMU500_FSR_TF              (1U << 1)  // Translation fault: the address has no valid page table entry.
#define SMMU500_FSR_AFF             (1U << 2)  // Access flag fault: a page table entry has its access flag clear.
#define SMMU500_FSR_PF              (1U << 3)  // Permission fault: the entry does not allow this direction.
#define SMMU500_FSR_EF              (1U << 4)  // External fault: the memory system aborted an access.
#define SMMU500_FSR_TLBMCF          (1U << 5)  // TLB match conflict: several cached entries matched one address.
#define SMMU500_FSR_TLBLKF          (1U << 6)  // TLB lock fault.
#define SMMU500_FSR_ASF             (1U << 7)  // Address size fault: an address had more bits than allowed.
#define SMMU500_FSR_UUT             (1U << 8)  // Unsupported upstream transaction sent by a device.
#define SMMU500_FSR_FORMAT          (3U << 9)  // Table format of the recorded fault. Read-only, not a fault.
#define SMMU500_FSR_SS              (1U << 30) // Stalled: a transaction waits inside the unit for CB_RESUME.
#define SMMU500_FSR_MULTI           (1U << 31) // Another fault arrived while FSR was nonzero. Its details are lost.

// Context fault syndrome fields.
#define SMMU500_FSYNR0_WRITE        (1U << 4)  // CB_FSYNR0.WNR: 1 for a write, 0 for a read.
#define SMMU500_CBFRSYNRA_SID       0xFFFFU    // CBFRSYNRA StreamID [15:0] of the faulting access.

// Fault status masks.
// W1C masks hold every bit that a write of 1 clears. FSR_FAULTS also holds SS,
// which software cannot clear. ORDINARY masks hold the bits that describe an
// access sent by a device (a device fault). The unit refused that access, so
// it stays healthy. Every other fault bit points at a table or register the
// kernel wrote, or at the unit itself, and fails the unit. MULTI is handled
// on its own, see fault.c. GFSR ICF counts as a device fault because the
// kernel closes a route by setting it to fault, see fault.c. FSR ASF is a
// device fault only when CB_FAR is above the input address range, see fault.c.
#define SMMU500_GFSR_ORDINARY       (SMMU500_GFSR_ICF | SMMU500_GFSR_USF | SMMU500_GFSR_UUT)
#define SMMU500_GFSR_W1C            0x8000017FU
#define SMMU500_FSR_FAULTS          0xC00001FEU
#define SMMU500_FSR_ORDINARY        (SMMU500_FSR_TF | SMMU500_FSR_PF | SMMU500_FSR_ASF | SMMU500_FSR_UUT)
#define SMMU500_FSR_W1C             0x800001FEU

// Host tests swap out MMIO reads, writes, and barriers at compile time for an
// in-memory hardware model. Production builds call the shared MMIO helpers in
// <arm64/mmio.h> directly without a runtime dispatch branch.
#ifdef SMMU500_TEST
#include <interrupts/types.h>
uint32_t SMMU500TestRead32(uintptr_t base, unsigned int offset);
uint64_t SMMU500TestRead64(uintptr_t base, unsigned int offset);
void SMMU500TestWrite32(uintptr_t base, unsigned int offset, uint32_t value);
void SMMU500TestWrite64(uintptr_t base, unsigned int offset, uint64_t value);
void SMMU500TestBarrier(void);
uuid_t SMMU500TestInterruptRegister(InterruptDescriptor_t* descriptor, unsigned int flags);
oserr_t SMMU500TestInterruptUnregister(uuid_t id);
#define __SMMU500Read32              SMMU500TestRead32
#define __SMMU500Read64              SMMU500TestRead64
#define __SMMU500Write32             SMMU500TestWrite32
#define __SMMU500Write64             SMMU500TestWrite64
#define __SMMU500Barrier             SMMU500TestBarrier
#define __SMMU500InterruptRegister   SMMU500TestInterruptRegister
#define __SMMU500InterruptUnregister SMMU500TestInterruptUnregister
#else
#include <interrupts/interrupts.h>
#define __SMMU500Read32              Arm64MmioRead32
#define __SMMU500Read64              Arm64MmioRead64
#define __SMMU500Write32             Arm64MmioWrite32
#define __SMMU500Write64             Arm64MmioWrite64
#define __SMMU500Barrier             Arm64MmioBarrier
#define __SMMU500InterruptRegister   InterruptRegister
#define __SMMU500InterruptUnregister InterruptUnregister
#endif

#endif //!__ARM_SMMU500_REGISTERS_H__
