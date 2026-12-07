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
 * GICv3 ITS registers and commands (GIC specification, Arm IHI 0069)
 *
 * The file has two parts with their own include guards:
 *   Definitions: register offsets, bit fields, command numbers and the
 *                position of each command field.
 *   Accessors:   the inline functions that read and write a mapped ITS
 *                frame, and the barrier before a command is handed over.
 * A host test defines __VALI_ARM64_ITS_ACCESSORS_H__ and its own accessors
 * before it includes the ITS sources, and keeps the definitions.
 */

#ifndef __VALI_ARM64_ITS_REGISTERS_H__
#define __VALI_ARM64_ITS_REGISTERS_H__

#include <os/osdefs.h>

// Register frames. An ITS has a 64 KiB control frame at its base, which
// holds every register below, and a 64 KiB translation frame right after
// it. The translation frame holds GITS_TRANSLATER, the register a device
// writes its EventID to (the doorbell). The kernel maps both frames.
#define GITS_FRAME_SIZE     0x10000U
#define GITS_REGISTERS_SIZE (2U * GITS_FRAME_SIZE)
#define GITS_TRANSLATER     (GITS_FRAME_SIZE + 0x40U)

// GITS_CTLR (32 bit) turns the ITS on and off.
//   Enabled [0]: the ITS translates doorbell writes and runs commands.
//   Quiescent [31], read only: the ITS is off and has finished every access
//     to memory. The tables and the queue may only be changed then.
#define GITS_CTLR           0x0000U
#define GITS_CTLR_ENABLED   (1U << 0)
#define GITS_CTLR_QUIESCENT (1U << 31)

// GITS_TYPER (64 bit, read only) says what the ITS supports.
//   Physical [0]: the ITS raises physical LPIs. The kernel needs this.
//   ITT_entry_size [7:4]: bytes per entry of a device's ITT, minus one.
//   ID_bits [12:8]: the number of EventID bits, minus one.
//   Devbits [17:13]: the number of DeviceID bits, minus one.
//   PTA [19]: how a command names the redistributor of a target CPU. 1 means
//     by its physical address, 0 means by its processor number (see
//     GICR_TYPER below).
//   HCC [31:24]: the number of collections the ITS holds in itself. A
//     collection table in RAM is only needed when this is zero.
#define GITS_TYPER                     0x0008U
#define GITS_TYPER_PHYSICAL            (1ULL << 0)
#define GITS_TYPER_ITT_ENTRY_SIZE_SHIFT 4U
#define GITS_TYPER_ITT_ENTRY_SIZE_MASK  0xfULL
#define GITS_TYPER_EVENT_ID_BITS_SHIFT  8U
#define GITS_TYPER_EVENT_ID_BITS_MASK   0x1fULL
#define GITS_TYPER_DEVICE_ID_BITS_SHIFT 13U
#define GITS_TYPER_DEVICE_ID_BITS_MASK  0x1fULL
#define GITS_TYPER_PTA                 (1ULL << 19)
#define GITS_TYPER_HCC_SHIFT           24U
#define GITS_TYPER_HCC_MASK            0xffULL

// GITS_PIDR2 (32 bit). ArchRev [7:4] is 3 for a GICv3 ITS and 4 for a GICv4
// ITS. A GICv4 ITS is driven through its GICv3 interface only.
#define GITS_PIDR2           0xffe8U
#define GITS_PIDR2_ARCH_MASK 0xf0U
#define GITS_PIDR2_ARCH_V3   0x30U
#define GITS_PIDR2_ARCH_V4   0x40U

// Fields that GITS_CBASER and every GITS_BASER<n> share. Each of these
// registers gives the ITS one table in RAM.
//   Valid [63]: the ITS may use the table.
//   InnerCache [61:59]: how the ITS caches the table. 1 is non-cacheable,
//     and 7 is write-back with read and write allocation.
//   OuterCache [55:53]: 0 means the same as InnerCache. The kernel always
//     writes 0.
//   Shareability [11:10]: 0 is non-shareable and 1 inner shareable. Inner
//     shareable means the ITS sees what the CPU has in its cache. An ITS
//     that cannot do that answers 0 when it is read back.
// InnerCache and Shareability can be fixed in hardware, so the kernel reads
// them back and uses what the ITS gives.
#define GITS_BASE_VALID              (1ULL << 63)
#define GITS_BASE_INNER_CACHE_SHIFT  59U
#define GITS_BASE_INNER_CACHE_MASK   (7ULL << GITS_BASE_INNER_CACHE_SHIFT)
#define GITS_BASE_NON_CACHEABLE      (1ULL << GITS_BASE_INNER_CACHE_SHIFT)
#define GITS_BASE_WRITE_BACK         (7ULL << GITS_BASE_INNER_CACHE_SHIFT)
#define GITS_BASE_SHAREABILITY_SHIFT 10U
#define GITS_BASE_SHAREABILITY_MASK  (3ULL << GITS_BASE_SHAREABILITY_SHIFT)
#define GITS_BASE_INNER_SHAREABLE    (1ULL << GITS_BASE_SHAREABILITY_SHIFT)

// GITS_CBASER (64 bit) gives the ITS its command queue.
//   Physical_Address [51:12]: where the queue starts. The kernel aligns the
//     queue to 64 KiB.
//   Size [7:0]: the number of 4 KiB pages in the queue, minus one.
// Writing GITS_CBASER sets the read offset in GITS_CREADR to 0.
#define GITS_CBASER              0x0080U
#define GITS_CBASER_ADDRESS_MASK 0x000ffffffffff000ULL
#define GITS_CBASER_SIZE_MASK    0xffULL

// GITS_CWRITER and GITS_CREADR (64 bit) hold byte offsets into the queue.
//   Offset [19:5]: the offset of a command, in steps of one command.
//   GITS_CWRITER Retry [0]: makes a stalled ITS try its command again. The
//     kernel never sets it.
//   GITS_CREADR Stalled [0], read only: the ITS stopped at a command it could
//     not run.
// The kernel writes commands from GITS_CWRITER on and then moves it past
// them. The ITS runs the commands and moves GITS_CREADR. When both offsets
// are equal, every command has been run.
#define GITS_CWRITER         0x0088U
#define GITS_CREADR          0x0090U
#define GITS_OFFSET_MASK     0x00000000000fffe0ULL
#define GITS_CREADR_STALLED  (1ULL << 0)

// GITS_BASER<n> (64 bit, n is 0 to 7) gives the ITS one of its tables.
//   Indirect [62]: the table has two levels (see the first level entry
//     below). An ITS that does not support it reads it back as 0.
//   Type [58:56], read only: what the table holds. 0 means the register is
//     not used. 1 is the device table, one entry per DeviceID. 4 is the
//     collection table, one entry per collection.
//   Entry_Size [52:48], read only: bytes per table entry, minus one.
//   Physical_Address [47:12]: where the table starts. The table must be
//     aligned to its page size. With 64 KiB pages bits 15:12 hold address
//     bits 51:48. Those bits are always zero for the kernel's tables, as the
//     device pool lies far below 2^48.
//   Page_Size [9:8]: the page size of the table. 0 is 4 KiB, 1 is 16 KiB and
//     2 is 64 KiB. The field can be fixed in hardware.
//   Size [7:0]: the number of pages in the table, minus one. For a two-level
//     table this is the first level.
#define GITS_BASER(n)               (0x0100U + 8U * (n))
#define GITS_BASER_COUNT            8U
#define GITS_BASER_INDIRECT         (1ULL << 62)
#define GITS_BASER_TYPE_SHIFT       56U
#define GITS_BASER_TYPE_MASK        7ULL
#define GITS_BASER_TYPE_NONE        0U
#define GITS_BASER_TYPE_DEVICE      1U
#define GITS_BASER_TYPE_COLLECTION  4U
#define GITS_BASER_ENTRY_SIZE_SHIFT 48U
#define GITS_BASER_ENTRY_SIZE_MASK  0x1fULL
#define GITS_BASER_ADDRESS_MASK     0x0000fffffffff000ULL
#define GITS_BASER_PAGE_SIZE_SHIFT  8U
#define GITS_BASER_PAGE_SIZE_MASK   (3ULL << GITS_BASER_PAGE_SIZE_SHIFT)
#define GITS_BASER_PAGE_SIZE_4K     0U
#define GITS_BASER_PAGE_SIZE_16K    1U
#define GITS_BASER_PAGE_SIZE_64K    2U
#define GITS_BASER_SIZE_MASK        0xffULL

// The largest table size the Size field of GITS_BASER<n> can give.
#define GITS_BASER_PAGE_LIMIT (GITS_BASER_SIZE_MASK + 1)

// A first level entry of a two-level device table (8 bytes). Each entry
// covers one page of the second level, so one page worth of DeviceIDs.
//   Valid [63]: the second level page exists.
//   Address [51:12]: where the second level page starts. The page is aligned
//     to the table's page size.
#define GITS_LEVEL1_ENTRY_SIZE 8U
#define GITS_LEVEL1_VALID      (1ULL << 63)

// GICR_TYPER of a redistributor. When GITS_TYPER.PTA is 0, a command names a
// target CPU by Processor_Number [23:8] of its redistributor's GICR_TYPER.
#define GITS_TARGET_GICR_TYPER             0x0008U
#define GITS_TARGET_PROCESSOR_NUMBER_SHIFT 8U
#define GITS_TARGET_PROCESSOR_NUMBER_MASK  0xffffULL

// An ITS command is 32 bytes: four 64-bit little-endian words. The command
// number is in bits 7:0 of word 0.
#define ITS_COMMAND_SIZE    32U
#define ITS_COMMAND_INT     0x03U
#define ITS_COMMAND_SYNC    0x05U
#define ITS_COMMAND_MAPD    0x08U
#define ITS_COMMAND_MAPC    0x09U
#define ITS_COMMAND_MAPTI   0x0aU
#define ITS_COMMAND_INV     0x0cU
#define ITS_COMMAND_DISCARD 0x0fU

// Command fields. Each command uses only some of them:
//   Word 0 DeviceID [63:32]: INT, MAPD, MAPTI, INV, DISCARD.
//   Word 1 EventID [31:0]: INT, MAPTI, INV, DISCARD.
//   Word 1 Size [4:0]: MAPD, the number of EventID bits of the device's ITT,
//     minus one.
//   Word 1 pINTID [63:32]: MAPTI, the interrupt ID of the LPI.
//   Word 2 ITT_addr [51:8]: MAPD, the address of the device's ITT. The ITT
//     must be 256 byte aligned.
//   Word 2 ICID [15:0]: MAPC and MAPTI, the collection.
//   Word 2 RDbase [51:16]: MAPC and SYNC, the target redistributor as
//     GITS_TYPER.PTA says. Its value is placed from bit 16 on.
//   Word 2 Valid [63]: MAPC and MAPD. 1 maps, 0 removes the mapping.
#define ITS_COMMAND_NUMBER_MASK      0xffULL
#define ITS_COMMAND_DEVICE_ID_SHIFT  32U
#define ITS_COMMAND_EVENT_ID_MASK    0xffffffffULL
#define ITS_COMMAND_ITT_SIZE_MASK    0x1fULL
#define ITS_COMMAND_LPI_SHIFT        32U
#define ITS_COMMAND_ITT_ADDRESS_MASK 0x000fffffffffff00ULL
#define ITS_COMMAND_COLLECTION_MASK  0xffffULL
#define ITS_COMMAND_TARGET_SHIFT     16U
#define ITS_COMMAND_TARGET_MASK      0x000fffffffff0000ULL
#define ITS_COMMAND_VALID            (1ULL << 63)

#endif //!__VALI_ARM64_ITS_REGISTERS_H__

#ifndef __VALI_ARM64_ITS_ACCESSORS_H__
#define __VALI_ARM64_ITS_ACCESSORS_H__

/**
 * @brief Reads a 32-bit register from a mapped ITS frame. The register must
 * be naturally aligned.
 *
 * @param base   The virtual address of the mapped control frame.
 * @param offset The byte offset of the register.
 * @return The register value. No barrier is issued.
 */
static inline uint32_t
__ItsRead32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    return *(volatile uint32_t*)(base + offset);
}

/**
 * @brief Writes a 32-bit register in a mapped ITS frame. The register must
 * be naturally aligned.
 *
 * @param base   The virtual address of the mapped control frame.
 * @param offset The byte offset of the register.
 * @param value  The value to write.
 */
static inline void
__ItsWrite32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint32_t     value)
{
    *(volatile uint32_t*)(base + offset) = value;
}

/**
 * @brief Reads a 64-bit register from a mapped ITS or redistributor frame.
 * The register must be naturally aligned.
 *
 * @param base   The virtual address of the mapped frame.
 * @param offset The byte offset of the register.
 * @return The register value. No barrier is issued.
 */
static inline uint64_t
__ItsRead64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    return *(volatile uint64_t*)(base + offset);
}

/**
 * @brief Writes a 64-bit register in a mapped ITS frame. The register must
 * be naturally aligned.
 *
 * @param base   The virtual address of the mapped control frame.
 * @param offset The byte offset of the register.
 * @param value  The value to write.
 */
static inline void
__ItsWrite64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint64_t     value)
{
    *(volatile uint64_t*)(base + offset) = value;
}

// Wait until every earlier write to RAM is complete, before a register
// write tells the ITS to read that memory. Used before GITS_CTLR.Enabled is
// set and before GITS_CWRITER is moved.
#define ITS_BARRIER() __asm__ volatile("dsb sy" ::: "memory")

#endif //!__VALI_ARM64_ITS_ACCESSORS_H__
