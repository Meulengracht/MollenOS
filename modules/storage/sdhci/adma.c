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
 * ADMA2 descriptor table builder. See adma.h for the format description.
 *
 * Entries are encoded byte by byte in little-endian order, which is the order
 * the controller reads them in. No structure is laid over the table memory, so
 * the result does not depend on host byte order or compiler padding.
 *
 * Nothing here logs. Every failure has its own return code, and the engine
 * logs it together with the request it belongs to.
 */

#include "adma.h"
#include <string.h>

// Highest device address the 32-bit format can hold.
#define __ADMA_32BIT_LAST_ADDRESS 0xFFFFFFFFULL

// Byte offsets inside one entry.
#define __ENTRY_ATTRIBUTES   0U
#define __ENTRY_LENGTH       2U
#define __ENTRY_ADDRESS_LOW  4U
#define __ENTRY_ADDRESS_HIGH 8U

static void
__WriteLe16(
    _In_ uint8_t* destination,
    _In_ uint16_t value)
{
    destination[0] = (uint8_t)(value & 0xFFU);
    destination[1] = (uint8_t)(value >> 8);
}

static void
__WriteLe32(
    _In_ uint8_t* destination,
    _In_ uint32_t value)
{
    destination[0] = (uint8_t)(value & 0xFFU);
    destination[1] = (uint8_t)((value >> 8) & 0xFFU);
    destination[2] = (uint8_t)((value >> 16) & 0xFFU);
    destination[3] = (uint8_t)(value >> 24);
}

static uint16_t
__ReadLe16(
    _In_ const uint8_t* source)
{
    return (uint16_t)(source[0] | ((uint16_t)source[1] << 8));
}

static uint32_t
__ReadLe32(
    _In_ const uint8_t* source)
{
    return (uint32_t)source[0] | ((uint32_t)source[1] << 8) |
           ((uint32_t)source[2] << 16) | ((uint32_t)source[3] << 24);
}

size_t
SDHCIAdmaEntrySize(
    _In_ enum SDHCIAdmaFormat format)
{
    switch (format) {
        case SDHCIAdmaFormat32:
            return SDHCI_ADMA_ENTRY_SIZE_32;
        case SDHCIAdmaFormat64:
            return SDHCI_ADMA_ENTRY_SIZE_64;
        default:
            return 0;
    }
}

static uint64_t
__TableAlignment(
    _In_ enum SDHCIAdmaFormat format)
{
    if (format == SDHCIAdmaFormat64) {
        return SDHCI_ADMA_TABLE_ALIGNMENT_64;
    }
    return SDHCI_ADMA_TABLE_ALIGNMENT_32;
}

// Checks that the bytes [address, address + length) exist and that the format
// can address every one of them. length must be nonzero.
static oserr_t
__CheckRange(
    _In_ enum SDHCIAdmaFormat format,
    _In_ uint64_t             address,
    _In_ uint64_t             length)
{
    uint64_t lastAddress;

    // Compare against the last byte instead of the end, so a range that ends
    // exactly at the top of the address space does not look like a wrap.
    if (length - 1U > UINT64_MAX - address) {
        return OS_EOVERFLOW;
    }
    lastAddress = address + (length - 1U);

    // The 32-bit format stores only 32 address bits, so a byte at or above
    // 4 GiB would silently become a lower address. Addresses with the top bit
    // set, like the Pi 4 device addresses from 0xc0000000, are still valid.
    if (format == SDHCIAdmaFormat32 && lastAddress > __ADMA_32BIT_LAST_ADDRESS) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
SDHCIAdmaTableInitialize(
    _Out_ SDHCIAdmaTable_t*    table,
    _In_  enum SDHCIAdmaFormat format,
    _In_  void*                entries,
    _In_  size_t               size,
    _In_  uint64_t             deviceAddress)
{
    size_t  entrySize;
    size_t  capacity;
    oserr_t status;

    entrySize = SDHCIAdmaEntrySize(format);
    if (table == NULL || entries == NULL || entrySize == 0 || size < entrySize) {
        return OS_EINVALPARAMS;
    }

    // The controller fetches entries with aligned reads from the table
    // address, 4 bytes for the 32-bit format and 8 bytes for the 64-bit one.
    if ((deviceAddress % __TableAlignment(format)) != 0) {
        return OS_EINVALPARAMS;
    }

    // The table address is written to the same kind of address register as
    // the data addresses, so it must fit the format too.
    status = __CheckRange(format, deviceAddress, (uint64_t)size);
    if (status != OS_EOK) {
        return status;
    }

    // The capacity comes from the allocation itself. Any bytes after the last
    // whole entry are never used.
    capacity = size / entrySize;
    if (capacity > UINT32_MAX) {
        capacity = UINT32_MAX;
    }

    // Clear the memory so that no entry has the valid bit set before the
    // first build.
    memset(entries, 0, size);
    table->Format = format;
    table->Entries = (uint8_t*)entries;
    table->Size = size;
    table->DeviceAddress = deviceAddress;
    table->Capacity = (uint32_t)capacity;
    table->EntryCount = 0;
    return OS_EOK;
}

// Number of entries one segment needs when it is cut into pieces of at most
// SDHCI_ADMA_ENTRY_MAXIMUM_LENGTH bytes. length must be nonzero.
static uint64_t
__PieceCount(
    _In_ uint64_t length)
{
    return ((length - 1U) / SDHCI_ADMA_ENTRY_MAXIMUM_LENGTH) + 1U;
}

// Checks every segment and the totals, and computes how many entries the
// chunk needs. Nothing is written to the table.
static oserr_t
__CheckSegments(
    _In_  const SDHCIAdmaTable_t*  table,
    _In_  const struct DMASegment* segments,
    _In_  uint32_t                 segmentCount,
    _In_  uint64_t                 length,
    _In_  uint32_t                 blockSize,
    _Out_ uint64_t*                entryCountOut)
{
    uint64_t total = 0;
    uint64_t entryCount = 0;
    uint32_t i;
    oserr_t  status;

    if (segments == NULL || segmentCount == 0 || blockSize == 0) {
        return OS_EINVALPARAMS;
    }

    // The controller moves whole blocks, so a partial block at the end would
    // leave it waiting for data the table never describes.
    if (length == 0 || (length % blockSize) != 0) {
        return OS_EINVALPARAMS;
    }

    for (i = 0; i < segmentCount; i++) {
        uint64_t address = segments[i].Address;
        uint64_t segmentLength = segments[i].Length;

        // A zero length has a special meaning in the length field (65,536
        // bytes), so an empty segment can never be encoded safely.
        if (segmentLength == 0) {
            return OS_EINVALPARAMS;
        }

        // ADMA2 moves data in 32-bit words. An address or length that is not a
        // multiple of four bytes is rejected or corrupted by many hosts.
        if ((address % SDHCI_ADMA_DATA_ALIGNMENT) != 0 ||
            (segmentLength % SDHCI_ADMA_DATA_ALIGNMENT) != 0) {
            return OS_EINVALPARAMS;
        }

        status = __CheckRange(table->Format, address, segmentLength);
        if (status != OS_EOK) {
            return status;
        }

        if (segmentLength > UINT64_MAX - total) {
            return OS_EOVERFLOW;
        }
        total += segmentLength;
        entryCount += __PieceCount(segmentLength);
    }

    // The table must describe exactly the bytes of the command. Too few and
    // the controller stops early with an error, too many and it writes or
    // reads memory the command does not cover.
    if (total != length) {
        return OS_EINVALPARAMS;
    }

    if (entryCount > table->Capacity) {
        return OS_EBUFFER;
    }
    *entryCountOut = entryCount;
    return OS_EOK;
}

static void
__WriteEntry(
    _In_ SDHCIAdmaTable_t* table,
    _In_ uint32_t          index,
    _In_ uint16_t          attributes,
    _In_ uint16_t          length,
    _In_ uint64_t          address)
{
    uint8_t* entry = table->Entries + ((size_t)index * SDHCIAdmaEntrySize(table->Format));

    __WriteLe16(entry + __ENTRY_ATTRIBUTES, attributes);
    __WriteLe16(entry + __ENTRY_LENGTH, length);
    __WriteLe32(entry + __ENTRY_ADDRESS_LOW, (uint32_t)(address & 0xFFFFFFFFU));
    if (table->Format == SDHCIAdmaFormat64) {
        __WriteLe32(entry + __ENTRY_ADDRESS_HIGH, (uint32_t)(address >> 32));
    }
}

// Clears the first entry so that the controller stops at once if it is ever
// started on a table whose build failed.
static void
__InvalidateTable(
    _In_ SDHCIAdmaTable_t* table)
{
    memset(table->Entries, 0, SDHCIAdmaEntrySize(table->Format));
    table->EntryCount = 0;
}

oserr_t
SDHCIAdmaTableBuild(
    _InOut_ SDHCIAdmaTable_t*        table,
    _In_    const struct DMASegment* segments,
    _In_    uint32_t                 segmentCount,
    _In_    uint64_t                 length,
    _In_    uint32_t                 blockSize)
{
    uint64_t entryCount;
    uint32_t index = 0;
    uint32_t i;
    oserr_t  status;

    if (table == NULL || table->Entries == NULL) {
        return OS_EINVALPARAMS;
    }

    // Check everything first, so a failure never leaves half a table behind.
    status = __CheckSegments(table, segments, segmentCount, length, blockSize, &entryCount);
    if (status != OS_EOK) {
        __InvalidateTable(table);
        return status;
    }

    for (i = 0; i < segmentCount; i++) {
        uint64_t address = segments[i].Address;
        uint64_t remaining = segments[i].Length;

        while (remaining > 0) {
            uint32_t pieceLength;
            uint16_t attributes = SDHCI_ADMA_ATTRIBUTE_VALID | SDHCI_ADMA_ACTION_TRANSFER;

            // Pieces stay a multiple of four because both the segment length
            // and the maximum piece length are.
            if (remaining > SDHCI_ADMA_ENTRY_MAXIMUM_LENGTH) {
                pieceLength = SDHCI_ADMA_ENTRY_MAXIMUM_LENGTH;
            } else {
                pieceLength = (uint32_t)remaining;
            }

            // The end attribute tells the controller that this is the last
            // entry. Without it the controller would fetch the next entry,
            // which is stale or cleared memory. Only the last piece of the
            // last segment gets it.
            if ((uint64_t)index + 1U == entryCount) {
                attributes |= SDHCI_ADMA_ATTRIBUTE_END;
            }

            // pieceLength is at most 65,532 here, so it fits the 16-bit field.
            __WriteEntry(table, index, attributes, (uint16_t)pieceLength, address);
            index++;
            address += pieceLength;
            remaining -= pieceLength;
        }
    }

    table->EntryCount = index;
    return OS_EOK;
}

oserr_t
SDHCIAdmaTableReadEntry(
    _In_  const SDHCIAdmaTable_t* table,
    _In_  uint32_t                index,
    _Out_ SDHCIAdmaEntry_t*       entryOut)
{
    const uint8_t* entry;

    if (table == NULL || table->Entries == NULL || entryOut == NULL || index >= table->Capacity) {
        return OS_EINVALPARAMS;
    }

    entry = table->Entries + ((size_t)index * SDHCIAdmaEntrySize(table->Format));
    entryOut->Attributes = __ReadLe16(entry + __ENTRY_ATTRIBUTES);
    entryOut->LengthField = __ReadLe16(entry + __ENTRY_LENGTH);
    entryOut->Address = __ReadLe32(entry + __ENTRY_ADDRESS_LOW);
    if (table->Format == SDHCIAdmaFormat64) {
        entryOut->Address |= (uint64_t)__ReadLe32(entry + __ENTRY_ADDRESS_HIGH) << 32;
    }
    return OS_EOK;
}

oserr_t
SDHCIAdmaTableFindEntry(
    _In_  const SDHCIAdmaTable_t* table,
    _In_  uint64_t                address,
    _Out_ uint32_t*               indexOut)
{
    uint64_t offset;
    uint64_t entrySize;

    if (table == NULL || indexOut == NULL) {
        return OS_EINVALPARAMS;
    }

    entrySize = SDHCIAdmaEntrySize(table->Format);
    if (entrySize == 0 || address < table->DeviceAddress) {
        return OS_ENOENT;
    }

    offset = address - table->DeviceAddress;
    if ((offset % entrySize) != 0 || (offset / entrySize) >= table->Capacity) {
        return OS_ENOENT;
    }
    *indexOut = (uint32_t)(offset / entrySize);
    return OS_EOK;
}
