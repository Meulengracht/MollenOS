/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * ADMA2 descriptor table builder.
 *
 * ADMA2 is the SDHCI scatter-gather DMA engine. Before a data command the
 * driver writes a table of descriptors into memory and programs the table's
 * device address into the controller. Each descriptor (entry) names one run
 * of device memory and its length. The controller walks the entries in order
 * and moves the data block by block until it reaches an entry marked as the
 * end of the table.
 *
 * This file only encodes and checks entries in plain memory. It makes no
 * syscalls, DMA calls or register accesses, so it can be tested on the host.
 * The engine allocates the table, writes the result to the controller and
 * issues the memory barrier that makes the entries visible to the device.
 */

#ifndef __SDHCI_ADMA_H__
#define __SDHCI_ADMA_H__

#include <os/osdefs.h>
#include <os/types/dma.h>

// Entry sizes in bytes. The 32-bit format is 16-bit attributes, 16-bit length
// and a 32-bit address. The 64-bit format adds the upper 32 address bits. The
// 16-byte entry of SDHCI version 4 mode is not supported.
#define SDHCI_ADMA_ENTRY_SIZE_32 8U
#define SDHCI_ADMA_ENTRY_SIZE_64 12U

// The device address of the table must be a multiple of this.
#define SDHCI_ADMA_TABLE_ALIGNMENT_32 4U
#define SDHCI_ADMA_TABLE_ALIGNMENT_64 8U

// Every data address and length must be a multiple of four bytes.
#define SDHCI_ADMA_DATA_ALIGNMENT 4U

// Largest length of one entry. The length field has 16 bits, and the value 0
// means 65,536 bytes. Some hosts reject that zero encoding, so entries are
// never longer than the largest multiple of four that fits: 65,532 bytes.
#define SDHCI_ADMA_ENTRY_MAXIMUM_LENGTH 65532U

// Entry attribute bits (bits 15:0 of the entry).
// The entry is valid. The controller stops with an ADMA error on an invalid entry.
#define SDHCI_ADMA_ATTRIBUTE_VALID     (1U << 0)
// Last entry of the table. The controller stops after this entry's data.
#define SDHCI_ADMA_ATTRIBUTE_END       (1U << 1)
// Raise the DMA interrupt after this entry. Not used by this driver.
#define SDHCI_ADMA_ATTRIBUTE_INTERRUPT (1U << 2)
// Action field, bits 5:4. Transfer moves data. Link jumps to another table
// and is not used by this driver. 0 is a no-op entry, also not used.
#define SDHCI_ADMA_ACTION_MASK         (0x3U << 4)
#define SDHCI_ADMA_ACTION_TRANSFER     (0x2U << 4)
#define SDHCI_ADMA_ACTION_LINK         (0x3U << 4)

// Selected descriptor format. It must match the DMA select field written to
// host control 1 (32-bit or 64-bit ADMA2).
enum SDHCIAdmaFormat {
    SDHCIAdmaFormat32,
    SDHCIAdmaFormat64
};

/**
 * @brief One reusable descriptor table.
 *
 * Set up by SDHCIAdmaTableInitialize. The memory behind Entries must stay
 * valid, and the controller must not run a transfer from it, while the table
 * is rebuilt. EntryCount is the number of entries the last successful build
 * wrote, or zero.
 */
typedef struct SDHCIAdmaTable {
    enum SDHCIAdmaFormat Format;
    // CPU view of the table memory.
    uint8_t*             Entries;
    // Size of the table memory in bytes.
    size_t               Size;
    // Device address of the first entry, as programmed into the controller.
    uint64_t             DeviceAddress;
    // Number of entries that fit in Size.
    uint32_t             Capacity;
    // Number of entries written by the last successful build.
    uint32_t             EntryCount;
} SDHCIAdmaTable_t;

/**
 * @brief One entry read back from a table, for diagnostics and tests.
 */
typedef struct SDHCIAdmaEntry {
    // Raw attribute bits, SDHCI_ADMA_ATTRIBUTE_* and SDHCI_ADMA_ACTION_*.
    uint16_t Attributes;
    // Raw 16-bit length field as stored. Zero would mean 65,536 bytes.
    uint16_t LengthField;
    // Data address. The upper 32 bits are zero in the 32-bit format.
    uint64_t Address;
} SDHCIAdmaEntry_t;

/**
 * @brief Return the size in bytes of one entry of a format.
 * @param format Descriptor format.
 * @return 8 or 12. Zero for an unknown format.
 */
__EXTERN size_t
SDHCIAdmaEntrySize(
    _In_ enum SDHCIAdmaFormat format);

/**
 * @brief Set up a table over memory the engine has allocated.
 *
 * The capacity is the memory size divided by the entry size, rounded down,
 * so a 4 KiB page holds 512 entries in the 32-bit format and 341 in the 64-bit
 * format. The whole memory is cleared, so no stale entry is valid.
 *
 * @param table Table to set up. Written only on success.
 * @param format Descriptor format.
 * @param entries CPU view of the table memory (DMABufferData).
 * @param size Size of the table memory in bytes (DMABufferSize).
 * @param deviceAddress Device address of the table memory, from the single
 *                      continuous segment that DMABufferSegments returns.
 * @return OS_EOK on success.
 *         OS_EINVALPARAMS for a NULL pointer, an unknown format, a size below
 *         one entry, or a device address that is not 4-byte (32-bit format)
 *         or 8-byte (64-bit format) aligned.
 *         OS_EOVERFLOW when deviceAddress + size wraps around.
 *         OS_ENOTSUPPORTED when part of the table lies at or above 4 GiB in
 *         the 32-bit format, where the controller cannot reach it.
 */
__EXTERN oserr_t
SDHCIAdmaTableInitialize(
    _Out_ SDHCIAdmaTable_t*    table,
    _In_  enum SDHCIAdmaFormat format,
    _In_  void*                entries,
    _In_  size_t               size,
    _In_  uint64_t             deviceAddress);

/**
 * @brief Write the entries for one mapped data chunk.
 *
 * Each segment becomes one or more transfer entries of at most 65,532 bytes,
 * in segment order. Only the last entry carries the end attribute. No link or
 * no-op entries are written. All input is checked before the first entry is
 * written.
 *
 * @param table Initialized table. The controller must not be using it.
 * @param segments Device segments of the chunk (DMAMappingSegments).
 * @param segmentCount Number of segments. Must be nonzero.
 * @param length Exact byte length of the chunk. Must equal the sum of the
 *               segment lengths and be a nonzero multiple of blockSize.
 * @param blockSize Block size of the command in bytes. Must be nonzero.
 * @return OS_EOK when EntryCount entries are written.
 *         OS_EINVALPARAMS for a NULL pointer, no segments, a zero-length
 *         segment, an address or length that is not a multiple of four, a
 *         total that differs from length, a zero blockSize, or a length that
 *         is zero or not a multiple of blockSize.
 *         OS_EOVERFLOW when a segment end or the running total wraps around.
 *         OS_ENOTSUPPORTED when a segment touches a byte at or above 4 GiB in
 *         the 32-bit format.
 *         OS_EBUFFER when the entries do not fit in the table.
 *         On every failure the first entry is cleared (so it is not valid and
 *         the controller would stop at once), EntryCount is zero and the rest
 *         of the table is left as it was.
 */
__EXTERN oserr_t
SDHCIAdmaTableBuild(
    _InOut_ SDHCIAdmaTable_t*        table,
    _In_    const struct DMASegment* segments,
    _In_    uint32_t                 segmentCount,
    _In_    uint64_t                 length,
    _In_    uint32_t                 blockSize);

/**
 * @brief Decode one entry of a table.
 * @param table Initialized table.
 * @param index Entry index. Must be below Capacity.
 * @param entryOut Receives the decoded entry.
 * @return OS_EOK, or OS_EINVALPARAMS for a NULL pointer or an index outside
 *         the table.
 */
__EXTERN oserr_t
SDHCIAdmaTableReadEntry(
    _In_  const SDHCIAdmaTable_t* table,
    _In_  uint32_t                index,
    _Out_ SDHCIAdmaEntry_t*       entryOut);

/**
 * @brief Find the entry index for a device address read from the controller's
 * ADMA system address register after an ADMA error.
 *
 * Whether that address points at the faulty entry or the one after it depends
 * on the ADMA error state, see SDHCI_ADMA_ERROR_STATUS in registers.h.
 *
 * @param table Initialized table.
 * @param address Device address from the ADMA system address register.
 * @param indexOut Receives the entry index.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL pointer, or OS_ENOENT when the
 *         address is outside the table or not at the start of an entry.
 */
__EXTERN oserr_t
SDHCIAdmaTableFindEntry(
    _In_  const SDHCIAdmaTable_t* table,
    _In_  uint64_t                address,
    _Out_ uint32_t*               indexOut);

#endif //!__SDHCI_ADMA_H__
