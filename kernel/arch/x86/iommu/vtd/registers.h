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
 * Intel VT-d registers and invalidation descriptors.
 * Only what the backend uses is defined here. Every offset and bit was
 * checked against QEMU 11.1.4 (hw/i386/intel_iommu_internal.h) and Linux
 * 7.4-rc5 (drivers/iommu/intel/iommu.h at commit 007722b8). Where only one
 * of the two defines a value, the comment says so.
 *
 * Register layout:
 * The registers of one unit lie in one window of at least 4 KiB, whose
 * address and size come from the DMAR table. The registers below are at fixed
 * offsets. The fault recording registers are not: the capability register
 * gives their offset and count.
 */

#ifndef __VTD_REGISTERS_H__
#define __VTD_REGISTERS_H__

#include <os/osdefs.h>
#include <x86/mmio.h>

// The smallest register window a unit can have, one 4 KiB page. It holds
// every register at a fixed offset below.
#define VTD_REGISTER_MIN_SIZE      0x1000U

// Register offsets. Width in brackets.
#define VTD_VERSION                0x000U // [32] Version of the VT-d architecture the unit follows.
#define VTD_CAPABILITY             0x008U // [64] What the unit supports (fields below).
#define VTD_EXTENDED_CAPABILITY    0x010U // [64] More of what the unit supports (fields below).
#define VTD_GLOBAL_COMMAND         0x018U // [32] Turns translation, the queue and others on and off.
#define VTD_GLOBAL_STATUS          0x01CU // [32] Shows which commands of VTD_GLOBAL_COMMAND took effect.
#define VTD_ROOT_TABLE_ADDRESS     0x020U // [64] Physical address of the root table.
#define VTD_FAULT_STATUS           0x034U // [32] Recorded faults and queue errors.
#define VTD_FAULT_CONTROL          0x038U // [32] Masks the fault interrupt.
#define VTD_PROTECTED_MEMORY       0x064U // [32] Turns the protected memory regions on and off.
#define VTD_QUEUE_HEAD             0x080U // [32] Next queue entry the unit reads.
#define VTD_QUEUE_TAIL             0x088U // [32] Entry after the last one software wrote.
#define VTD_QUEUE_ADDRESS          0x090U // [64] Physical address and size of the queue.
#define VTD_COMPLETION_STATUS      0x09CU // [32] Completion of a wait entry that asks for an interrupt.

// Version register. Bits 7:4 hold the major and bits 3:0 the minor version.
// Neither source names these fields. QEMU reports 0x10, version 1.0.
#define VTD_VERSION_MAJOR_SHIFT    4U
#define VTD_VERSION_FIELD_MASK     0xFU

// Capability register fields.
// ND, bits 2:0: the unit has 2^(4 + 2 * ND) domain IDs. 7 is not a valid
// value, as it would need 18 bits and a domain ID field holds 16.
#define VTD_CAP_DOMAINS_MASK       0x7ULL
#define VTD_CAP_DOMAINS_MAX        6U
// RWBF, bit 4: software must flush the unit's write buffer after it changes
// a table. Linux only. QEMU never sets it.
#define VTD_CAP_WRITE_BUFFER       (1ULL << 4)
// CM, bit 7: caching mode. The unit may cache entries that are not present,
// so every change to a table needs an invalidation.
#define VTD_CAP_CACHING_MODE       (1ULL << 7)
// SAGAW, bits 12:8: which table depths the unit can walk. Bit 1 of the field
// is 39 address bits (3 levels), bit 2 is 48 address bits (4 levels) and bit 3 is
// 57 address bits (5 levels). Linux names no single bits. QEMU has names for the
// first two only.
#define VTD_CAP_TABLE_39BIT        (0x2ULL << 8)
#define VTD_CAP_TABLE_48BIT        (0x4ULL << 8)
#define VTD_CAP_TABLE_57BIT        (0x8ULL << 8)
// MGAW, bits 21:16: the widest device address the unit translates, minus one.
#define VTD_CAP_WIDTH_SHIFT        16U
#define VTD_CAP_WIDTH_MASK         0x3FULL
// FRO, bits 33:24: offset of the first fault recording register, in units of
// 16 bytes from the start of the register window.
#define VTD_CAP_FAULT_OFFSET_SHIFT 24U
#define VTD_CAP_FAULT_OFFSET_MASK  0x3FFULL
// NFR, bits 47:40: number of fault recording registers, minus one.
#define VTD_CAP_FAULT_COUNT_SHIFT  40U
#define VTD_CAP_FAULT_COUNT_MASK   0xFFULL
// DWD, bit 54, and DRD, bit 55: the unit can wait for writes or reads that
// are in flight when it invalidates its IOTLB (see VTD_DESC_IOTLB_DRAIN_*).
#define VTD_CAP_DRAIN_WRITE        (1ULL << 54)
#define VTD_CAP_DRAIN_READ         (1ULL << 55)

// Extended capability register fields.
// C, bit 0: the unit reads its tables through the CPU caches (coherent
// walks). When clear, software must write table changes back to memory with
// clflush first. Linux only. QEMU clears it, and defines no name for it.
#define VTD_ECAP_COHERENT          (1ULL << 0)
// QI, bit 1: the unit has the invalidation queue.
#define VTD_ECAP_QUEUED            (1ULL << 1)
// PT, bit 6: a context entry can pass the DMA of its device through
// untranslated (VTD_CONTEXT_PASS_THROUGH). Checked against Linux 6.12
// (ecap_pass_through) and QEMU 9.2.0 (VTD_ECAP_PT).
#define VTD_ECAP_PASS_THROUGH      (1ULL << 6)

// Global command and global status bits. The status bit of a command is at
// the same position as the command bit.
// - Translation (TE/TES, bit 31): the unit translates DMA.
// - Root pointer (SRTP/RTPS, bit 30): the unit takes the root table address
//   from VTD_ROOT_TABLE_ADDRESS.
// - Queue (QIE/QIES, bit 26): the unit reads the invalidation queue.
// - Interrupt remapping (IRE/IRES, bit 25): not used by this backend.
#define VTD_GLOBAL_TRANSLATION     (1U << 31)
#define VTD_GLOBAL_ROOT_POINTER    (1U << 30)
#define VTD_GLOBAL_QUEUE           (1U << 26)
#define VTD_GLOBAL_REMAPPING       (1U << 25)

// One-shot command bits. Software sets one of them to start an action that
// happens once. Their status bits only report that the action happened. A
// command value built from the status register must have them cleared, or
// the write repeats the action. The bits are SRTP (30), SFL (29), WBF (27)
// and SIRTP (24). Both sources define these four bits. That they are the
// one-shot ones is from the VT-d specification (section 11.4.4), read from
// memory.
#define VTD_GLOBAL_ONE_SHOT        ((1U << 30) | (1U << 29) | (1U << 27) | (1U << 24))

// Fault status bits. PPF and FRI are read only. The others are cleared by
// writing 1. QEMU clears PFO and IQE this way (its write-1-to-clear mask of
// the register is 0x11) and derives PPF from the records. Linux clears PFO,
// IQE, ICE and ITE by writing 1. ICE and ITE are Linux only. QEMU never sets
// them.
#define VTD_FAULT_STATUS_OVERFLOW      (1U << 0) // PFO: a fault was lost, all records were in use.
#define VTD_FAULT_STATUS_PENDING       (1U << 1) // PPF: at least one fault record holds a fault.
#define VTD_FAULT_STATUS_QUEUE_ERROR   (1U << 4) // IQE: the queue held an entry the unit refused.
#define VTD_FAULT_STATUS_COMPLETION    (1U << 5) // ICE: a device TLB invalidation completion error.
#define VTD_FAULT_STATUS_TIMEOUT       (1U << 6) // ITE: a device TLB invalidation timed out.
#define VTD_FAULT_STATUS_QUEUE_ERRORS  \
    (VTD_FAULT_STATUS_QUEUE_ERROR | VTD_FAULT_STATUS_COMPLETION | VTD_FAULT_STATUS_TIMEOUT)
#define VTD_FAULT_STATUS_CLEAR         (VTD_FAULT_STATUS_OVERFLOW | VTD_FAULT_STATUS_QUEUE_ERRORS)

// FRI, bits 15:8 of the fault status register: the index of the fault record
// that got the first fault while PPF was clear. The unit does not move it when
// records are freed, so it can name a record that was freed since.
#define VTD_FAULT_STATUS_INDEX_SHIFT   8U
#define VTD_FAULT_STATUS_INDEX_MASK    0xFFU

// Fault control bit IM, bit 31: masks the fault interrupt. Faults are still
// recorded while it is set.
#define VTD_FAULT_CONTROL_MASK     (1U << 31)

// Protected memory enable bits. A unit can have two memory regions that it
// keeps all DMA away from, also while translation is off. Firmware can use
// them to guard memory during boot.
// - EPM, bit 31: software asks for the regions to be on.
// - PRS, bit 0: the regions are on. It follows EPM once the change is done.
#define VTD_PROTECTED_MEMORY_ENABLE (1U << 31)
#define VTD_PROTECTED_MEMORY_STATUS (1U << 0)

// Fault recording registers. Each is 16 bytes, read as one 64-bit and two
// 32-bit parts:
// - Offset 0 [64]: FI, bits 63:12, the page of the device address. Bits 11:0
//   are reserved.
// - Offset 8 [32]: SID, bits 15:0, the requester ID of the device.
// - Offset 12 [32]: FR, bits 7:0, the fault reason. T, bit 30, is 1 for a
//   read and 0 for a write. F, bit 31 (bit 127 of the record), is set while
//   the record holds a fault, and writing 1 to it frees the record.
// Both sources define the same positions (QEMU VTD_FRCD_*, Linux
// dma_frcd_*). The PASID fields are not used.
#define VTD_FAULT_RECORD_SIZE      16U
#define VTD_FAULT_RECORD_ADDRESS   0U
#define VTD_FAULT_RECORD_SOURCE    8U
#define VTD_FAULT_RECORD_FLAGS     12U
#define VTD_FAULT_RECORD_PAGE_MASK 0xFFFFFFFFFFFFF000ULL
#define VTD_FAULT_RECORD_SOURCE_MASK 0xFFFFU
#define VTD_FAULT_RECORD_REASON_MASK 0xFFU
#define VTD_FAULT_RECORD_READ      (1U << 30)
#define VTD_FAULT_RECORD_FAULT     (1U << 31)

// Fault reasons of legacy mode that the backend tells apart (QEMU enum
// VTDFaultReason, Linux dma_remap_fault_reasons). Every other reason means a
// table the kernel wrote is malformed, or a feature the backend never turns
// on.
#define VTD_FAULT_ROOT_NOT_PRESENT    0x1U // The root entry of the requester's bus is not present.
#define VTD_FAULT_CONTEXT_NOT_PRESENT 0x2U // The context entry of the requester is not present.
#define VTD_FAULT_ADDRESS_TOO_HIGH    0x4U // The device address is above the width of the walk.
#define VTD_FAULT_WRITE_REFUSED       0x5U // A write found no entry with write permission.
#define VTD_FAULT_READ_REFUSED        0x6U // A read found no entry with read permission.

// Invalidation queue registers. With 16-byte entries, the head and tail hold
// an entry index in bits 18:4. The queue address holds a 4 KiB aligned
// physical address, DW in bit 11 (32-byte entries, scalable mode only) and
// QS in bits 2:0 (2^(8 + QS) entries). This backend writes DW 0 and QS 0, so
// the queue is one page of 256 entries.
#define VTD_QUEUE_INDEX_SHIFT      4U
#define VTD_QUEUE_INDEX_MASK       0x7FFF0U

// Completion status bit IWC, bit 0: a wait entry with its interrupt flag
// completed. QEMU only. This backend never sets that flag.
#define VTD_COMPLETION_STATUS_WAIT 1U

// Invalidation descriptors. Every queue entry is 16 bytes, two 64-bit words.
// Bits 3:0 of word 0 hold the type. Reserved bits must be zero.
#define VTD_DESC_TYPE_MASK         0xFULL
#define VTD_DESC_CONTEXT           0x1ULL // Drops entries of the context cache.
#define VTD_DESC_IOTLB             0x2ULL // Drops translations of the IOTLB.
#define VTD_DESC_WAIT              0x5ULL // Waits until all earlier entries are done.

// Context cache invalidation, word 0. The granularity is in bits 5:4. The
// domain ID is in bits 31:16, the requester ID (source ID) in bits 47:32 and
// the function mask in bits 49:48. Word 1 is zero. A device invalidation
// drops the cached context entry of one requester that is tagged with the
// given domain ID. A unit in caching mode tags the "not present" answers it
// cached with domain ID 0.
#define VTD_DESC_CONTEXT_GLOBAL    (1ULL << 4)
#define VTD_DESC_CONTEXT_DEVICE    (3ULL << 4)
#define VTD_DESC_DOMAIN_SHIFT      16U
#define VTD_DESC_SOURCE_SHIFT      32U

// IOTLB invalidation, word 0. The granularity is in bits 5:4. DW (bit 6) and
// DR (bit 7) make the unit wait for writes and reads in flight first. The
// domain ID is in bits 31:16, at VTD_DESC_DOMAIN_SHIFT. Word 1 holds an
// address for page invalidations only, so it is zero here. QEMU does not name
// DW and DR, and its reserved bit mask leaves bits 6 and 7 free.
#define VTD_DESC_IOTLB_GLOBAL      (1ULL << 4)
#define VTD_DESC_IOTLB_DOMAIN      (2ULL << 4)
#define VTD_DESC_IOTLB_DRAIN_WRITE (1ULL << 6)
#define VTD_DESC_IOTLB_DRAIN_READ  (1ULL << 7)

// Wait descriptor, word 0. SW (bit 5) makes the unit write the 32-bit value
// in bits 63:32 to the physical address in word 1 once every earlier entry is
// done. The address must be 4-byte aligned.
#define VTD_DESC_WAIT_STATUS_WRITE (1ULL << 5)
#define VTD_DESC_WAIT_DATA_SHIFT   32U

// Tables in RAM that the unit walks (legacy mode). Their layout was checked
// against QEMU (VTD_ROOT_ENTRY_*, VTD_CONTEXT_ENTRY_*, VTD_SS_*) and Linux
// (struct root_entry, struct context_entry, generic_pt/fmt/vtdss.h).
//
// Root table: one 4 KiB page of 256 entries of 16 bytes, one entry for each
// PCI bus, indexed by the bus number. Word 0 holds the present bit (bit 0) and
// the physical address of the bus's context table (bits 63:12). Word 1 is
// reserved in legacy mode and stays zero.
#define VTD_ROOT_ENTRY_PRESENT     (1ULL << 0)
#define VTD_ROOT_ENTRY_WORDS       2U

// Context table: one 4 KiB page of 256 entries of 16 bytes, one entry for
// each device and function on the bus, indexed by bits 7:0 of the requester
// ID.
// Word 0: present (bit 0), fault processing disable (bit 1, kept 0 so faults
// are recorded), translation type (bits 3:2) and the physical address of the
// page table root (bits 63:12). Type 0 means "translate through the page
// table". Type 2 is pass through: the device address is the physical address,
// and the entry names no page table.
// Word 1: address width (bits 2:0) and domain ID (bits 23:8). The address
// width is the number of table levels minus 2: 1 for 3 levels (39 bits), 2
// for 4 levels (48 bits), 3 for 5 levels (57 bits).
#define VTD_CONTEXT_PRESENT        (1ULL << 0)
#define VTD_CONTEXT_PASS_THROUGH   (2ULL << 2)
#define VTD_CONTEXT_WORDS          2U
#define VTD_CONTEXT_WIDTH(levels)  ((uint64_t)(levels) - 2U)
#define VTD_CONTEXT_DOMAIN_SHIFT   8U

// Second-level page table entries, 8 bytes each. Read (bit 0) and write (bit
// 1) permit device reads and writes. An entry with neither is empty. Bit 7
// marks a large page in the levels that allow one. This backend never writes
// it. Bits 51:12 hold the physical address of the next table or of the page.
// Snoop (bit 11) is never set either.
#define VTD_PAGE_READ              (1ULL << 0)
#define VTD_PAGE_WRITE             (1ULL << 1)
#define VTD_PAGE_LARGE             (1ULL << 7)
#define VTD_PAGE_ADDRESS_MASK      0x000FFFFFFFFFF000ULL

// The interrupt address range. On x86 a device sends a message interrupt (MSI)
// by writing to an address in this range, which selects the CPU, and the data
// it writes holds the vector. The unit takes a write to the range as an
// interrupt request before it looks at any table. A buffer at such a device
// address would never get the data, and every write to it would arrive as an
// interrupt. Both ends are inclusive. QEMU's model of the unit uses the same
// range (VTD_INTERRUPT_ADDR_FIRST and VTD_INTERRUPT_ADDR_LAST).
#define VTD_INTERRUPT_RANGE_FIRST  0xFEE00000ULL
#define VTD_INTERRUPT_RANGE_LAST   0xFEEFFFFFULL

// Host unit tests compile with VTD_TEST to send register reads, writes and
// barriers to a register model. Production kernel builds have no runtime
// dispatch and call the MMIO helpers of <x86/mmio.h>.
#ifdef VTD_TEST
uint32_t VTDTestRead32(uintptr_t base, unsigned int offset);
uint64_t VTDTestRead64(uintptr_t base, unsigned int offset);
void VTDTestWrite32(uintptr_t base, unsigned int offset, uint32_t value);
void VTDTestWrite64(uintptr_t base, unsigned int offset, uint64_t value);
void VTDTestBarrier(void);
#define __VTDRead32 VTDTestRead32
#define __VTDRead64 VTDTestRead64
#define __VTDWrite32 VTDTestWrite32
#define __VTDWrite64 VTDTestWrite64
#define __VTDBarrier VTDTestBarrier
#else
#define __VTDRead32 X86MmioRead32
#define __VTDRead64 X86MmioRead64
#define __VTDWrite32 X86MmioWrite32
#define __VTDWrite64 X86MmioWrite64
#define __VTDBarrier X86MmioBarrier
#endif

#endif //!__VTD_REGISTERS_H__
