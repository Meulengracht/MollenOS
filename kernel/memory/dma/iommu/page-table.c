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
 * IOMMU Page Table Builder
 * Table page allocation and entry management for every IOMMU backend. Reserves
 * every table page a mapping might need up front, so writing leaf entries
 * never has to allocate memory. Pages the mapping turned out not to need go
 * back to the pool once all its leaf entries are written. The backend's format
 * decides the bits of each entry (see page-table.h).
 */

#include <debug.h>
#include <heap.h>
#include <limits.h>
#include <string.h>

#include <dma/iommu/page-table.h>

// Tracks one allocated 4 KiB table page. Using one heap record per page lets
// __LinkSparePage move a page from a mapping's SparePages list directly into
// table->Pages without another allocation.
typedef struct __TablePage {
    element_t             Link;
    DMAIOMMUMemoryBlock_t Block;
} __TablePage_t;

// Notifies the backend that table consistency broke. Callers log the cause.
static oserr_t
__FailTable(
    _In_ const DMAIOMMUPageTable_t* table,
    _In_ oserr_t                    status)
{
    table->Unit->Fail(table->Unit->Context, status);
    return status;
}

// Returns the entry width in bytes (4 or 8). Zero defaults to 8 so
// existing 64-bit formats do not need to set EntrySize.
static uint32_t
__FormatEntrySize(
    _In_ const DMAIOMMUPageTableFormat_t* format)
{
    return format->EntrySize == 0 ? 8U : format->EntrySize;
}

// Returns the number of device address bits indexed by each table level (9 or
// 10). Zero defaults to 9 for 512-entry 64-bit tables.
static unsigned int
__FormatLevelBits(
    _In_ const DMAIOMMUPageTableFormat_t* format)
{
    return format->LevelBits == 0 ? DMA_IOMMU_PAGE_TABLE_LEVEL_BITS : format->LevelBits;
}

// Returns the number of entries in one 4 KiB table page for format.
static uint64_t
__FormatLevelEntries(
    _In_ const DMAIOMMUPageTableFormat_t* format)
{
    return 1ULL << __FormatLevelBits(format);
}

// Reads entry index from a table page whose entries are entrySize bytes wide.
static uint64_t
__ReadEntry(
    _In_ const volatile void* table,
    _In_ uint32_t             entrySize,
    _In_ uint64_t             index)
{
    if (entrySize == 4U) {
        return ((const volatile uint32_t*)table)[index];
    }
    return ((const volatile uint64_t*)table)[index];
}

// Returns the CPU pointer to entry index inside table for flushing.
static volatile void*
__EntryPointer(
    _In_ volatile void* table,
    _In_ uint32_t       entrySize,
    _In_ uint64_t       index)
{
    return (volatile uint8_t*)table + index * entrySize;
}

// Writes one entry of entrySize bytes into table at index.
static oserr_t
__WriteEntry(
    _In_ const DMAIOMMUPageTable_t* table,
    _In_ volatile void*             tableBase,
    _In_ uint32_t                   entrySize,
    _In_ uint64_t                   index,
    _In_ uint64_t                   value)
{
    if (entrySize == 4U) {
        if ((value >> 32) != 0) {
            ERROR("__WriteEntry: encoded value %llx overflows 32-bit entry at %llx",
                  (unsigned long long)value, (unsigned long long)table->Unit->UnitAddress);
            return __FailTable(table, OS_EUNKNOWN);
        }
        ((volatile uint32_t*)tableBase)[index] = (uint32_t)value;
        return OS_EOK;
    }
    ((volatile uint64_t*)tableBase)[index] = value;
    return OS_EOK;
}

// Passes a range of table memory the builder has just written to the unit's
// Flush hook. Units with coherent table walks have no hook.
static void
__FlushEntries(
    _In_ const DMAIOMMUPageTable_t* table,
    _In_ const volatile void*       entries,
    _In_ size_t                     length)
{
    const DMAIOMMUPageTableConfig_t* unit = table->Unit;

    if (unit->Flush != NULL) {
        unit->Flush(unit->Context, (const void*)entries, length);
    }
}

// Returns the right shift that turns a device address into the entry index at
// depth (0 for the root). Every level below takes LevelBits more address bits,
// and the leaf table at depth Levels - 1 uses the bits just above the 12-bit offset.
static unsigned int
__LevelShift(
    _In_ const DMAIOMMUPageTableFormat_t* format,
    _In_ unsigned int                     depth)
{
    return DMA_IOMMU_PAGE_SHIFT + __FormatLevelBits(format) * (format->Levels - 1U - depth);
}

// Returns the mask that keeps the entry index at depth after the shift. Every
// table below the root has 2^LevelBits entries. The root has 2^RootPageShift
// pages, so its index takes RootPageShift more address bits.
static uint64_t
__IndexMask(
    _In_ const DMAIOMMUPageTableFormat_t* format,
    _In_ unsigned int                     depth)
{
    uint64_t entries = __FormatLevelEntries(format);

    if (depth == 0) {
        return (entries << format->RootPageShift) - 1U;
    }
    return entries - 1U;
}

// Returns the size of the root in bytes: 2^RootPageShift pages of 4 KiB.
static size_t
__RootSize(
    _In_ const DMAIOMMUPageTableFormat_t* format)
{
    return (size_t)DMA_IOMMU_PAGE_SIZE << format->RootPageShift;
}

// Frees every page in pages back to the table memory pool. If returning a
// page fails, that page stays in the list and the unit is marked failed so
// the pool can never be reused.
static oserr_t
__FreePages(
    _In_ const DMAIOMMUPageTable_t* table,
    _In_ list_t*                    pages)
{
    const DMAIOMMUPageTableConfig_t* unit = table->Unit;
    __TablePage_t*                   page;
    oserr_t                          status;

    while (pages->head != NULL) {
        page = pages->head->value;

        status = DMAIOMMUMemoryFree(unit->Memory, &page->Block);
        if (status != OS_EOK) {
            ERROR("__FreePages: freeing page %llx at %llx failed: %u",
                  (unsigned long long)page->Block.PhysicalAddress, (unsigned long long)unit->UnitAddress, status);
            return __FailTable(table, status);
        }

        if (list_remove(pages, &page->Link) != 0) {
            ERROR("__FreePages: unlinking page at %llx failed", (unsigned long long)unit->UnitAddress);
            return __FailTable(table, OS_EUNKNOWN);
        }
        kfree(page);
    }
    return OS_EOK;
}

// Checks that a value is a non-zero power of two.
static bool
__IsPowerOfTwo(
    _In_ uint64_t value)
{
    return value != 0 && (value & (value - 1ULL)) == 0;
}

// Checks that the unit has a format the builder can walk: 2 to 6 levels, a
// matching EntrySize/LevelBits pair filling 4 KiB pages, a root of at most 16
// pages, valid optional large-leaf hint sizes, all required entry callbacks,
// and a walk that covers the unit's AddressLimit.
static oserr_t
__ValidateFormat(
    _In_ const DMAIOMMUPageTableConfig_t* unit)
{
    const DMAIOMMUPageTableFormat_t* format = unit->Format;
    uint32_t                         entrySize;
    unsigned int                     levelBits;
    unsigned int                     coveredBits;
    uint64_t                         tableReach;
    uint64_t                         previousSize;

    if (format == NULL) {
        ERROR("__ValidateFormat: unit at %llx has no table format", (unsigned long long)unit->UnitAddress);
        return OS_EINVALPARAMS;
    }

    if (format->Levels < DMA_IOMMU_PAGE_TABLE_MIN_LEVELS || format->Levels > DMA_IOMMU_PAGE_TABLE_MAX_LEVELS) {
        ERROR("__ValidateFormat: %u table levels at %llx are not supported",
              format->Levels, (unsigned long long)unit->UnitAddress);
        return OS_EINVALPARAMS;
    }

    if (format->EntrySize != 0 && format->EntrySize != 4U && format->EntrySize != 8U) {
        ERROR("__ValidateFormat: entry size %u at %llx is not supported",
              format->EntrySize, (unsigned long long)unit->UnitAddress);
        return OS_EINVALPARAMS;
    }

    if (format->LevelBits != 0 &&
        (format->LevelBits < DMA_IOMMU_PAGE_TABLE_MIN_LEVEL_BITS ||
         format->LevelBits > DMA_IOMMU_PAGE_TABLE_MAX_LEVEL_BITS)) {
        ERROR("__ValidateFormat: %u index bits per level at %llx are not supported",
              format->LevelBits, (unsigned long long)unit->UnitAddress);
        return OS_EINVALPARAMS;
    }

    entrySize = __FormatEntrySize(format);
    levelBits = __FormatLevelBits(format);
    if ((size_t)DMA_IOMMU_PAGE_SIZE != ((size_t)1U << levelBits) * entrySize) {
        ERROR("__ValidateFormat: %u-byte entries with %u index bits at %llx do not match one %u-byte table page",
              entrySize, levelBits, (unsigned long long)unit->UnitAddress, DMA_IOMMU_PAGE_SIZE);
        return OS_EINVALPARAMS;
    }

    if (format->RootPageShift > DMA_IOMMU_PAGE_TABLE_MAX_ROOT_PAGE_SHIFT) {
        ERROR("__ValidateFormat: root page shift %u at %llx is above the most supported, %u",
              format->RootPageShift, (unsigned long long)unit->UnitAddress,
              DMA_IOMMU_PAGE_TABLE_MAX_ROOT_PAGE_SHIFT);
        return OS_EINVALPARAMS;
    }

    if (format->EncodeTable == NULL || format->EncodeLeaf == NULL ||
        format->IsTable == NULL || format->GetAddress == NULL) {
        ERROR("__ValidateFormat: table format at %llx is missing a callback", (unsigned long long)unit->UnitAddress);
        return OS_EINVALPARAMS;
    }

    if (format->LeafSizeCount > DMA_IOMMU_PAGE_TABLE_MAX_LEAF_SIZES) {
        ERROR("__ValidateFormat: leaf size count %u at %llx exceeds %u",
              format->LeafSizeCount, (unsigned long long)unit->UnitAddress,
              DMA_IOMMU_PAGE_TABLE_MAX_LEAF_SIZES);
        return OS_EINVALPARAMS;
    }

    if (format->LeafSizeCount != 0) {
        if (format->EncodeLeafSized == NULL) {
            ERROR("__ValidateFormat: leaf size hints at %llx require EncodeLeafSized",
                  (unsigned long long)unit->UnitAddress);
            return OS_EINVALPARAMS;
        }
        tableReach = (uint64_t)DMA_IOMMU_PAGE_SIZE << levelBits;
        previousSize = UINT64_MAX;
        for (uint32_t i = 0; i < format->LeafSizeCount; i++) {
            uint64_t leafSize = format->LeafSizes[i];

            if (!__IsPowerOfTwo(leafSize) || leafSize <= DMA_IOMMU_PAGE_SIZE ||
                leafSize > tableReach || leafSize >= previousSize) {
                ERROR("__ValidateFormat: invalid leaf hint size %llu at index %u at %llx",
                      (unsigned long long)leafSize, i, (unsigned long long)unit->UnitAddress);
                return OS_EINVALPARAMS;
            }
            previousSize = leafSize;
        }
    }

    // A walk with Levels levels covers the 12 offset bits plus LevelBits per
    // level, and a root of 2^RootPageShift pages adds RootPageShift bits. A
    // device address above that would wrap around in the root table and use
    // the same entries as a lower address.
    coveredBits = DMA_IOMMU_PAGE_SHIFT + levelBits * format->Levels +
                  format->RootPageShift;
    if (coveredBits < 64U && (unit->AddressLimit >> coveredBits) != 0) {
        ERROR("__ValidateFormat: address limit %llx at %llx needs more than the %u bits of %u table levels "
              "and a root of %u pages",
              (unsigned long long)unit->AddressLimit, (unsigned long long)unit->UnitAddress,
              coveredBits, format->Levels, 1U << format->RootPageShift);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
DMAIOMMUPageTableCreate(
    _In_ DMAIOMMUPageTable_t*             table,
    _In_ const DMAIOMMUPageTableConfig_t* unit)
{
    size_t  rootSize;
    oserr_t status;

    table->Unit = unit;
    list_construct(&table->Pages);

    status = __ValidateFormat(unit);
    if (status != OS_EOK) {
        return status;
    }

    // A root of several pages is one contiguous block, aligned to its own
    // size, because the hardware reads it as one table from a single base
    // address. A one-page root is 4 KiB and 4 KiB aligned, as every table.
    rootSize = __RootSize(unit->Format);
    status = DMAIOMMUMemoryAllocate(
        unit->Memory,
        rootSize,
        rootSize,
        &table->Root
    );
    if (status != OS_EOK) {
        if (unit->Memory->State == DMAIOMMUMemoryFailed) {
            ERROR("DMAIOMMUPageTableCreate: root table allocation at %llx failed: %u",
                  (unsigned long long)unit->UnitAddress, status);
            __FailTable(table, status);
        }
        return status;
    }

    // The pool zeroed the root, so every entry is empty. A unit whose walks
    // do not see the CPU caches must read those zeros from memory once the
    // backend hands the root to the hardware. That covers every page of a
    // root of several pages.
    __FlushEntries(table, table->Root.VirtualAddress, rootSize);
    return OS_EOK;
}

oserr_t
DMAIOMMUPageTableDestroy(
    _In_ DMAIOMMUPageTable_t* table)
{
    const DMAIOMMUPageTableConfig_t* unit = table->Unit;
    oserr_t                          status;

    status = __FreePages(table, &table->Pages);
    if (status != OS_EOK) {
        return status;
    }

    // The root block records its own length, so a root of several pages goes
    // back to the pool in this one call.
    status = DMAIOMMUMemoryFree(unit->Memory, &table->Root);
    if (status != OS_EOK) {
        ERROR("DMAIOMMUPageTableDestroy: freeing root table at %llx failed: %u",
              (unsigned long long)unit->UnitAddress, status);
        return __FailTable(table, status);
    }
    return OS_EOK;
}

// Validates one physical scatter-gather chunk: it must be non-empty, 4 KiB
// aligned, reachable by this IOMMU, and fit within the remaining mapping size.
static oserr_t
__ValidateExtent(
    _In_ const DMAIOMMUPageTable_t* table,
    _In_ const SHMSG_t*             extent,
    _In_ uint64_t                   remaining)
{
    const DMAIOMMUPageTableConfig_t* unit = table->Unit;
    uint64_t                         address = extent->Address;
    uint64_t                         length = extent->Length;

    if (length == 0 || address % DMA_IOMMU_PAGE_SIZE != 0 || length % DMA_IOMMU_PAGE_SIZE != 0) {
        WARNING("__ValidateExtent: extent %llx, length %llx is empty or not page aligned",
                (unsigned long long)address, (unsigned long long)length);
        return OS_EINVALPARAMS;
    }

    if (address > unit->PhysicalLimit || length - 1 > unit->PhysicalLimit - address) {
        WARNING("__ValidateExtent: extent %llx, length %llx exceeds the physical limit %llx at %llx",
                (unsigned long long)address, (unsigned long long)length,
                (unsigned long long)unit->PhysicalLimit, (unsigned long long)unit->UnitAddress);
        return OS_EINVALPARAMS;
    }

    if (length > remaining) {
        WARNING("__ValidateExtent: extent length %llx exceeds the remaining mapping length %llx",
                (unsigned long long)length, (unsigned long long)remaining);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Checks the mapping's device address range, transfer direction, page kind
// and physical extents before any table pages are reserved.
static oserr_t
__ValidateMapping(
    _In_ const DMAIOMMUPageTable_t*     table,
    _In_ const DMAIOMMUMappingConfig_t* config)
{
    const DMAIOMMUPageTableConfig_t* unit = table->Unit;
    uint64_t                         total = 0;
    int                              index;
    oserr_t                          status;

    if (config == NULL || config->Extents == NULL || config->ExtentCount <= 0 || config->Length == 0) {
        WARNING("__ValidateMapping: mapping has no extents or no length");
        return OS_EINVALPARAMS;
    }

    if ((config->DeviceAddress % DMA_IOMMU_PAGE_SIZE) != 0 || (config->Length % DMA_IOMMU_PAGE_SIZE) != 0) {
        WARNING("__ValidateMapping: device address %llx or length %llx is not page aligned",
                (unsigned long long)config->DeviceAddress, (unsigned long long)config->Length);
        return OS_EINVALPARAMS;
    }

    // Subtracting DeviceAddress from AddressLimit checks the end byte without
    // overflowing 64-bit arithmetic.
    if (config->DeviceAddress > unit->AddressLimit ||
        config->Length - 1 > unit->AddressLimit - config->DeviceAddress) {
        WARNING("__ValidateMapping: device range %llx, length %llx exceeds the address limit %llx at %llx",
                (unsigned long long)config->DeviceAddress, (unsigned long long)config->Length,
                (unsigned long long)unit->AddressLimit, (unsigned long long)unit->UnitAddress);
        return OS_EINVALPARAMS;
    }

    if (config->Direction != DMAToDevice && config->Direction != DMAFromDevice &&
        config->Direction != DMABidirectional) {
        WARNING("__ValidateMapping: invalid direction %u", (uint32_t)config->Direction);
        return OS_EINVALPARAMS;
    }

    if (config->Kind != DMAIOMMUPageRam && config->Kind != DMAIOMMUPageDeviceRegister) {
        WARNING("__ValidateMapping: invalid page kind %u", (uint32_t)config->Kind);
        return OS_EINVALPARAMS;
    }

    // Sum every extent to ensure the physical chunks match Length exactly.
    for (index = 0; index < config->ExtentCount; index++) {
        status = __ValidateExtent(table, &config->Extents[index], config->Length - total);
        if (status != OS_EOK) {
            return status;
        }
        total += config->Extents[index].Length;
    }

    if (total != config->Length) {
        WARNING("__ValidateMapping: extents cover %llx bytes, mapping length is %llx",
                (unsigned long long)total, (unsigned long long)config->Length);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Counts the maximum number of table pages this mapping might need if none of
// the tables below the root exist yet. At each depth above the leaf table,
// (last >> shift) - (start >> shift) + 1 gives the number of distinct entries
// the range crosses, and each of them may need one table page below it. The
// root is never counted, as DMAIOMMUPageTableCreate allocated it whole. Its
// size does not change the count either: the root index only has more bits,
// and every entry it crosses still links one page.
static uint64_t
__CountTablePages(
    _In_ const DMAIOMMUPageTableConfig_t* unit,
    _In_ const DMAIOMMUMappingConfig_t*   config)
{
    uint64_t     last = config->DeviceAddress + config->Length - 1;
    uint64_t     count = 0;
    unsigned int depth;
    unsigned int shift;

    for (depth = 0; depth < unit->Format->Levels - 1U; depth++) {
        shift = __LevelShift(unit->Format, depth);
        count += (last >> shift) - (config->DeviceAddress >> shift) + 1;
    }
    return count;
}

// Pre-allocates count zeroed 4 KiB table pages and appends them to
// mapping->SparePages. If an allocation fails partway through, already
// allocated pages stay on SparePages so the caller can release them.
static oserr_t
__ReservePages(
    _In_ const DMAIOMMUPageTable_t*  table,
    _In_ DMAIOMMUPageTableMapping_t* mapping,
    _In_ uint64_t                    count)
{
    const DMAIOMMUPageTableConfig_t* unit = table->Unit;
    __TablePage_t*                   page;
    oserr_t                          status;

    while (count-- != 0) {
        page = kmalloc(sizeof(__TablePage_t));
        if (page == NULL) {
            return OS_EOOM;
        }

        memset(page, 0, sizeof(__TablePage_t));
        ELEMENT_INIT(&page->Link, 0, page);

        status = DMAIOMMUMemoryAllocate(
            unit->Memory,
            DMA_IOMMU_PAGE_SIZE,
            DMA_IOMMU_PAGE_SIZE,
            &page->Block
        );
        if (status != OS_EOK) {
            if (unit->Memory->State == DMAIOMMUMemoryFailed) {
                ERROR("__ReservePages: table page allocation at %llx failed: %u",
                      (unsigned long long)unit->UnitAddress, status);
                __FailTable(table, status);
            }
            kfree(page);
            return status;
        }

        if (list_append(&mapping->SparePages, &page->Link) != 0) {
            // The new page could not be tracked on SparePages, so leave its
            // pool block allocated and fail the unit to prevent reuse.
            ERROR("__ReservePages: page insertion at %llx failed", (unsigned long long)unit->UnitAddress);
            return __FailTable(table, OS_EUNKNOWN);
        }
    }
    return OS_EOK;
}

oserr_t
DMAIOMMUPageTableMappingReserve(
    _In_ DMAIOMMUPageTable_t*           table,
    _In_ const DMAIOMMUMappingConfig_t* config,
    _In_ DMAIOMMUPageTableMapping_t*    mapping)
{
    const DMAIOMMUPageTableConfig_t* unit = table->Unit;
    uint64_t                         count;
    oserr_t                          status;
    oserr_t                          cleanupStatus;

    mapping->Config = config;
    mapping->InstalledBytes = 0;
    list_construct(&mapping->SparePages);

    status = __ValidateMapping(table, config);
    if (status != OS_EOK) {
        return status;
    }

    if (table->MappingCount == UINT32_MAX) {
        WARNING("DMAIOMMUPageTableMappingReserve: table at %llx has too many mappings",
                (unsigned long long)unit->UnitAddress);
        return OS_EOVERFLOW;
    }

    // Reject a request whose worst-case page count exceeds the entire table
    // memory pool up front, since another mapping may use up shared paths
    // before this mapping gets installed.
    count = __CountTablePages(unit, config);
    if (count > unit->Memory->PageCount) {
        WARNING("DMAIOMMUPageTableMappingReserve: mapping needs %llu table pages, more than the arena can hold",
                (unsigned long long)count);
        return OS_EOOM;
    }

    status = __ReservePages(table, mapping, count);
    if (status != OS_EOK) {
        cleanupStatus = __FreePages(table, &mapping->SparePages);
        if (cleanupStatus != OS_EOK) {
            // Leave SparePages intact while the unit failure prevents reuse.
            return cleanupStatus;
        }
        return status;
    }

    table->MappingCount++;
    return OS_EOK;
}

oserr_t
DMAIOMMUPageTableMappingRelease(
    _In_ DMAIOMMUPageTable_t*        table,
    _In_ DMAIOMMUPageTableMapping_t* mapping)
{
    oserr_t status;

    if (table->MappingCount == 0) {
        ERROR("DMAIOMMUPageTableMappingRelease: no mapping is reserved at %llx",
              (unsigned long long)table->Unit->UnitAddress);
        return __FailTable(table, OS_EUNKNOWN);
    }

    status = __FreePages(table, &mapping->SparePages);
    if (status != OS_EOK) {
        return status;
    }

    table->MappingCount--;
    return OS_EOK;
}

// Moves one pre-allocated table page from mapping->SparePages to table->Pages
// and links its physical address into empty entryIndex inside parentTable at
// depth level. Once linked, the page stays on table->Pages until
// DMAIOMMUPageTableDestroy runs.
static oserr_t
__LinkSparePage(
    _In_ DMAIOMMUPageTable_t*        table,
    _In_ DMAIOMMUPageTableMapping_t* mapping,
    _In_ volatile void*              parentTable,
    _In_ uint64_t                    entryIndex,
    _In_ unsigned int                level)
{
    const DMAIOMMUPageTableConfig_t* unit = table->Unit;
    uint32_t                         entrySize = __FormatEntrySize(unit->Format);
    __TablePage_t*                   page;
    uint64_t                         encoded;
    oserr_t                          status;

    if (mapping->SparePages.head == NULL) {
        ERROR("__LinkSparePage: no spare pages left at %llx", (unsigned long long)unit->UnitAddress);
        return __FailTable(table, OS_EUNKNOWN);
    }

    page = mapping->SparePages.head->value;
    if (list_remove(&mapping->SparePages, &page->Link) != 0) {
        ERROR("__LinkSparePage: unlinking spare page at %llx failed", (unsigned long long)unit->UnitAddress);
        return __FailTable(table, OS_EUNKNOWN);
    }

    if (list_append(&table->Pages, &page->Link) != 0) {
        ERROR("__LinkSparePage: inserting table page at %llx failed", (unsigned long long)unit->UnitAddress);
        return __FailTable(table, OS_EUNKNOWN);
    }

    // The zeroed page must reach memory before the parent entry points at it,
    // so the IOMMU never reads old data as child entries. Flush (if the unit
    // has one) writes it out of the CPU caches, and the barrier orders it
    // before the entry write.
    __FlushEntries(table, page->Block.VirtualAddress, DMA_IOMMU_PAGE_SIZE);
    unit->Barrier();
    encoded = unit->Format->EncodeTable(page->Block.PhysicalAddress, level);
    status = __WriteEntry(table, parentTable, entrySize, entryIndex, encoded);
    if (status != OS_EOK) {
        return status;
    }
    __FlushEntries(table, __EntryPointer(parentTable, entrySize, entryIndex), entrySize);
    return OS_EOK;
}

// Decodes the entry found at depth level into the CPU virtual address of the
// next table, checking that the entry links a table inside the unit's pool.
// A damaged entry is logged and returns OS_EUNKNOWN. The caller decides
// whether that fails the unit.
static oserr_t
__DecodeTableEntry(
    _In_  const DMAIOMMUPageTable_t* table,
    _In_  uint64_t                   entry,
    _In_  unsigned int               level,
    _Out_ volatile void**            tableOut)
{
    const DMAIOMMUPageTableConfig_t* unit = table->Unit;
    const DMAIOMMUMemory_t*          memory = unit->Memory;
    uint64_t                         physical;
    uint64_t                         offset;

    if (!unit->Format->IsTable(entry, level)) {
        ERROR("__DecodeTableEntry: entry %llx at %llx is not a table",
              (unsigned long long)entry, (unsigned long long)unit->UnitAddress);
        return OS_EUNKNOWN;
    }

    physical = unit->Format->GetAddress(entry);
    if (physical < memory->Allocation.PhysicalBase) {
        ERROR("__DecodeTableEntry: table %llx is below the arena at %llx",
              (unsigned long long)physical, (unsigned long long)unit->UnitAddress);
        return OS_EUNKNOWN;
    }

    offset = physical - memory->Allocation.PhysicalBase;
    if (offset > memory->Allocation.Length - DMA_IOMMU_PAGE_SIZE) {
        ERROR("__DecodeTableEntry: table %llx is above the arena at %llx",
              (unsigned long long)physical, (unsigned long long)unit->UnitAddress);
        return OS_EUNKNOWN;
    }

    *tableOut = (volatile void*)(memory->Mapping + offset);
    return OS_EOK;
}

// Like __DecodeTableEntry, but a damaged entry fails the unit. The calls that
// write and clear leaves use it, as they cannot go on with a damaged table.
static oserr_t
__FollowTableEntry(
    _In_  const DMAIOMMUPageTable_t* table,
    _In_  uint64_t                   entry,
    _In_  unsigned int               level,
    _Out_ volatile void**            tableOut)
{
    oserr_t status;

    status = __DecodeTableEntry(table, entry, level, tableOut);
    if (status != OS_EOK) {
        return __FailTable(table, status);
    }
    return OS_EOK;
}

// Walks from Root down to the leaf table and index for address. Set install to
// true during writes so missing tables are filled from SparePages, and false
// during clears so a missing table is reported as table damage.
static oserr_t
__FindLeaf(
    _In_  DMAIOMMUPageTable_t*        table,
    _In_  DMAIOMMUPageTableMapping_t* mapping,
    _In_  uint64_t                    address,
    _In_  bool                        install,
    _Out_ volatile void**             leafTableOut,
    _Out_ uint64_t*                   leafIndexOut)
{
    const DMAIOMMUPageTableFormat_t* format = table->Unit->Format;
    uint32_t                         entrySize = __FormatEntrySize(format);
    uint64_t                         levelMask = __FormatLevelEntries(format) - 1U;
    volatile void*                   current = table->Root.VirtualAddress;
    uint64_t                         index;
    uint64_t                         entry;
    unsigned int                     depth;
    oserr_t                          status;

    for (depth = 0; depth < format->Levels - 1U; depth++) {
        index = (address >> __LevelShift(format, depth)) & __IndexMask(format, depth);
        entry = __ReadEntry(current, entrySize, index);

        if (entry == DMA_IOMMU_PAGE_TABLE_EMPTY && install) {
            status = __LinkSparePage(table, mapping, current, index, depth);
            if (status != OS_EOK) {
                return status;
            }
            entry = __ReadEntry(current, entrySize, index);
        }

        status = __FollowTableEntry(table, entry, depth, &current);
        if (status != OS_EOK) {
            return status;
        }
    }

    *leafTableOut = current;
    *leafIndexOut = (address >> DMA_IOMMU_PAGE_SHIFT) & levelMask;
    return OS_EOK;
}

// Chooses the largest contiguous page size hint covering the current 4 KiB
// page inside an extent. Both the device range and physical range for that
// aligned run must match in low offset bits and fit inside the extent.
static uint64_t
__SelectLeafSize(
    _In_ const DMAIOMMUPageTableFormat_t* format,
    _In_ uint64_t                         extentDeviceBase,
    _In_ uint64_t                         extentPhysicalBase,
    _In_ uint64_t                         extentLength,
    _In_ uint64_t                         extentOffset)
{
    uint64_t deviceAddress = extentDeviceBase + extentOffset;
    uint64_t physicalAddress = extentPhysicalBase + extentOffset;

    for (uint32_t i = 0; i < format->LeafSizeCount; i++) {
        uint64_t size = format->LeafSizes[i];
        uint64_t offsetInRun = deviceAddress & (size - 1ULL);

        if ((physicalAddress & (size - 1ULL)) == offsetInRun &&
            extentOffset >= offsetInRun &&
            extentLength - (extentOffset - offsetInRun) >= size) {
            return size;
        }
    }
    return DMA_IOMMU_PAGE_SIZE;
}

oserr_t
DMAIOMMUPageTableWriteLeaves(
    _In_ DMAIOMMUPageTable_t*        table,
    _In_ DMAIOMMUPageTableMapping_t* mapping,
    _In_ DMAIOMMUPageTablePoll_t     poll,
    _In_ void*                       pollContext)
{
    const DMAIOMMUPageTableFormat_t* format = table->Unit->Format;
    const DMAIOMMUMappingConfig_t*   config = mapping->Config;
    uint32_t                         entrySize = __FormatEntrySize(format);
    volatile void*                   leafTable;
    uint64_t                         leafIndex;
    uint64_t                         extentDeviceBase = config->DeviceAddress;
    uint64_t                         deviceAddress;
    uint64_t                         physicalAddress;
    uint64_t                         leafSize;
    uint64_t                         encoded;
    uint64_t                         extentOffset;
    int                              index;
    oserr_t                          status;

    // Walk every 4 KiB page of every extent in order, bumping InstalledBytes
    // after each write so a mid-loop stop leaves a single contiguous prefix.
    for (index = 0; index < config->ExtentCount; index++) {
        for (extentOffset = 0; extentOffset < config->Extents[index].Length; extentOffset += DMA_IOMMU_PAGE_SIZE) {
            status = poll(pollContext);
            if (status != OS_EOK) {
                return status;
            }

            deviceAddress = config->DeviceAddress + mapping->InstalledBytes;
            status = __FindLeaf(table, mapping, deviceAddress, true, &leafTable, &leafIndex);
            if (status != OS_EOK) {
                return status;
            }

            if (__ReadEntry(leafTable, entrySize, leafIndex) != DMA_IOMMU_PAGE_TABLE_EMPTY) {
                ERROR("DMAIOMMUPageTableWriteLeaves: device address %llx is already mapped at %llx",
                      (unsigned long long)deviceAddress, (unsigned long long)table->Unit->UnitAddress);
                return OS_EEXISTS;
            }

            physicalAddress = config->Extents[index].Address + extentOffset;
            if (format->EncodeLeafSized != NULL) {
                leafSize = __SelectLeafSize(
                    format,
                    extentDeviceBase,
                    config->Extents[index].Address,
                    config->Extents[index].Length,
                    extentOffset
                );
                encoded = format->EncodeLeafSized(
                    physicalAddress,
                    leafSize,
                    config->Direction,
                    config->Kind
                );
            } else {
                encoded = format->EncodeLeaf(
                    physicalAddress,
                    config->Direction,
                    config->Kind
                );
            }
            status = __WriteEntry(table, leafTable, entrySize, leafIndex, encoded);
            if (status != OS_EOK) {
                return status;
            }
            __FlushEntries(table, __EntryPointer(leafTable, entrySize, leafIndex), entrySize);
            mapping->InstalledBytes += DMA_IOMMU_PAGE_SIZE;
        }
        extentDeviceBase += config->Extents[index].Length;
    }

    // Every table this mapping needs is now linked and stays in table->Pages
    // until DMAIOMMUPageTableDestroy. Clearing the leaves, or writing them
    // again after a clear, needs no spare page. Return the unused ones, so
    // other mappings of the unit can reserve them. They were never linked, so
    // the hardware cannot be walking them. A write that stopped above keeps
    // its spare pages until DMAIOMMUPageTableMappingRelease.
    status = __FreePages(table, &mapping->SparePages);
    if (status != OS_EOK) {
        return status;
    }
    return OS_EOK;
}

oserr_t
DMAIOMMUPageTableClearLeaves(
    _In_ DMAIOMMUPageTable_t*        table,
    _In_ DMAIOMMUPageTableMapping_t* mapping,
    _In_ DMAIOMMUPageTablePoll_t     poll,
    _In_ void*                       pollContext)
{
    uint32_t       entrySize = __FormatEntrySize(table->Unit->Format);
    volatile void* leafTable;
    uint64_t       leafIndex;
    uint64_t       deviceAddress;
    oserr_t        status;

    // Clear from the end of the written range down to zero so an interrupted
    // unmap leaves a contiguous prefix that a later retry can finish cleanly.
    while (mapping->InstalledBytes != 0) {
        status = poll(pollContext);
        if (status != OS_EOK) {
            return status;
        }

        deviceAddress = mapping->Config->DeviceAddress + mapping->InstalledBytes - DMA_IOMMU_PAGE_SIZE;
        status = __FindLeaf(table, mapping, deviceAddress, false, &leafTable, &leafIndex);
        if (status != OS_EOK) {
            return status;
        }
        status = __WriteEntry(table, leafTable, entrySize, leafIndex, DMA_IOMMU_PAGE_TABLE_EMPTY);
        if (status != OS_EOK) {
            return status;
        }
        __FlushEntries(table, __EntryPointer(leafTable, entrySize, leafIndex), entrySize);
        mapping->InstalledBytes -= DMA_IOMMU_PAGE_SIZE;
    }
    return OS_EOK;
}

oserr_t
DMAIOMMUPageTableReadLeaf(
    _In_  const DMAIOMMUPageTable_t* table,
    _In_  uint64_t                   deviceAddress,
    _Out_ uint64_t*                  entryOut)
{
    const DMAIOMMUPageTableConfig_t* unit = table->Unit;
    uint32_t                         entrySize = __FormatEntrySize(unit->Format);
    uint64_t                         levelMask = __FormatLevelEntries(unit->Format) - 1U;
    volatile void*                   current = table->Root.VirtualAddress;
    uint64_t                         entry;
    unsigned int                     level;
    oserr_t                          status;

    *entryOut = DMA_IOMMU_PAGE_TABLE_EMPTY;
    if (deviceAddress > unit->AddressLimit) {
        WARNING("DMAIOMMUPageTableReadLeaf: device address %llx is above the address limit %llx at %llx",
                (unsigned long long)deviceAddress, (unsigned long long)unit->AddressLimit,
                (unsigned long long)unit->UnitAddress);
        return OS_EINVALPARAMS;
    }

    // Walk from the root to the leaf table. An empty entry on the way means
    // no table was ever linked for this address, so no leaf is installed.
    for (level = 0; level + 1U < unit->Format->Levels; level++) {
        entry = __ReadEntry(
            current,
            entrySize,
            (deviceAddress >> __LevelShift(unit->Format, level)) & __IndexMask(unit->Format, level)
        );
        if (entry == DMA_IOMMU_PAGE_TABLE_EMPTY) {
            return OS_EOK;
        }

        status = __DecodeTableEntry(table, entry, level, &current);
        if (status != OS_EOK) {
            return status;
        }
    }

    *entryOut = __ReadEntry(current, entrySize, (deviceAddress >> DMA_IOMMU_PAGE_SHIFT) & levelMask);
    return OS_EOK;
}
