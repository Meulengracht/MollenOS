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
 * IOMMU Page Table Builder Interface
 * Builds the page tables of one DMA address space for an IOMMU whose tables
 * are 4 KiB pages of 512 entries of 64 bits or 1024 entries of 32 bits. Only
 * the root may be larger: a format can ask for a root of 2, 4, 8 or 16 pages
 * placed one after the other. The backend supplies the table format: the
 * number of levels, entry width, index bits per level, size of the root and the
 * bits of an entry. This code walks the tables, reserves every table page a
 * mapping may need before anything is written, returns the pages that were not
 * needed once the mapping is written, and writes and clears leaf entries so
 * that an interrupted call can be resumed. Each backend runs its own barriers
 * and TLB invalidations around these calls.
 */

#ifndef __DMA_IOMMU_PAGE_TABLE_H__
#define __DMA_IOMMU_PAGE_TABLE_H__

#include <ds/list.h>

#include <dma/iommu/backend.h>
#include <dma/iommu/memory.h>

// Default geometry for 64-bit formats, and the supported level-bit bounds.
// 9 bits select 512 entries of 8 bytes per 4 KiB page. 10 bits select 1024
// entries of 4 bytes per 4 KiB page.
#define DMA_IOMMU_PAGE_SHIFT                12U
#define DMA_IOMMU_PAGE_SIZE                 4096U
#define DMA_IOMMU_PAGE_TABLE_ENTRIES        512U
#define DMA_IOMMU_PAGE_TABLE_LEVEL_BITS     9U
#define DMA_IOMMU_PAGE_TABLE_MIN_LEVEL_BITS 9U
#define DMA_IOMMU_PAGE_TABLE_MAX_LEVEL_BITS 10U
#define DMA_IOMMU_PAGE_TABLE_MAX_LEAF_SIZES 3U

// The fewest and the most levels a format can have. With 9 bits per level, 3
// levels translate 39 bits of device address, 4 levels 48 bits, 5 levels 57
// bits and 6 levels all 64 bits. With 10 bits per level, 2 levels translate
// 32 bits (4 GiB).
#define DMA_IOMMU_PAGE_TABLE_MIN_LEVELS 2U
#define DMA_IOMMU_PAGE_TABLE_MAX_LEVELS 6U

// The largest root a format can ask for, as a shift of the page count: a
// shift of 4 is a root of 16 pages (64 KiB). Hardware that joins root pages,
// such as the Arm stage 2 walk, allows at most 16 of them.
#define DMA_IOMMU_PAGE_TABLE_MAX_ROOT_PAGE_SHIFT 4U

// An empty entry is zero in every format. Hardware treats it as "nothing
// mapped here", and the builder fills it with a table link or a leaf.
#define DMA_IOMMU_PAGE_TABLE_EMPTY 0ULL

/**
 * @brief How one kind of IOMMU lays out its 4 KiB page tables.
 *
 * The builder does the walk and manages the table pages. The format decides
 * the entry width, bits per level and bits of an entry. Levels counts the
 * tables from the root to the leaf table, 2 to 6. The root has depth 0 and the
 * leaf table has depth Levels - 1. EntrySize is 8 bytes (or 0 for default 8)
 * with LevelBits 9 (or 0 for default 9), or EntrySize 4 with LevelBits 10.
 * The entry used at depth d is
 * (address >> (12 + LevelBits * (Levels - 1 - d))) & ((1 << LevelBits) - 1).
 *
 * RootPageShift sets the size of the root, 0 to 4. The root is
 * 2^RootPageShift pages of 4 KiB placed one after the other, and the hardware
 * reads them as one table of (1 << LevelBits) * 2^RootPageShift entries. The
 * root index then takes RootPageShift more address bits.
 *
 * All callbacks are pure. They read no memory and keep no state.
 *
 * EncodeTable returns the entry that links the 4 KiB table at tableAddress.
 * level is the depth of the table that holds the entry (0 for the root).
 *
 * EncodeLeaf returns the entry that maps the 4 KiB page at pageAddress.
 * Devices never get execute permission. direction decides the rest:
 * DMAToDevice (the device reads memory) allows reads only, DMAFromDevice (the
 * device writes memory) allows writes only, and DMABidirectional allows both.
 * kind decides the memory type of the page: cached normal memory for
 * DMAIOMMUPageRam, uncached device memory for DMAIOMMUPageDeviceRegister.
 *
 * LeafSizeCount and LeafSizes optionally name up to three larger contiguous
 * page sizes (strictly descending powers of two, between 8 KiB and one full
 * leaf table, for example 4 MiB, 1 MiB and 64 KiB on BCM2712). When
 * LeafSizeCount is nonzero, EncodeLeafSized is required and receives the chosen
 * hint size for aligned contiguous runs within an extent, or
 * DMA_IOMMU_PAGE_SIZE otherwise. Every 4 KiB leaf entry is still written.
 *
 * IsTable returns true when entry, found at depth level, links a next table.
 * GetAddress returns the physical address of the table that entry links.
 * The builder only calls GetAddress after IsTable returned true.
 *
 * Neither EncodeTable nor EncodeLeaf may return DMA_IOMMU_PAGE_TABLE_EMPTY.
 */
typedef struct DMAIOMMUPageTableFormat {
    unsigned int Levels;
    uint64_t     (*EncodeTable)(uint64_t tableAddress, unsigned int level);
    uint64_t     (*EncodeLeaf)(uint64_t pageAddress, enum DMADirection direction, enum DMAIOMMUPageKind kind);
    bool         (*IsTable)(uint64_t entry, unsigned int level);
    uint64_t     (*GetAddress)(uint64_t entry);
    unsigned int RootPageShift;
    uint32_t     EntrySize;
    uint32_t     LevelBits;
    uint32_t     LeafSizeCount;
    uint64_t     LeafSizes[DMA_IOMMU_PAGE_TABLE_MAX_LEAF_SIZES];
    uint64_t     (*EncodeLeafSized)(uint64_t pageAddress, uint64_t pageSize,
                                    enum DMADirection direction, enum DMAIOMMUPageKind kind);
} DMAIOMMUPageTableFormat_t;

/**
 * @brief The hooks and limits of one IOMMU unit, as the builder needs them.
 *
 * Each backend embeds one of these in its unit record. Set Context,
 * UnitAddress, Memory, Barrier, Fail and Flush when the unit is created, and
 * Format, AddressLimit and PhysicalLimit once the hardware has been probed.
 * Tables keep a pointer to this record, so the unit must outlive all of its
 * page tables.
 *
 * UnitAddress names the unit in log lines, usually the physical base of its
 * registers. The builder only prints it. Memory is the table memory pool
 * that every table page comes from. AddressLimit is the highest device
 * address the unit can translate, and PhysicalLimit is the highest physical
 * address it can reach (both inclusive).
 *
 * Barrier makes earlier CPU writes to table memory visible to the IOMMU. The
 * builder calls it after a new table page is ready and before the parent
 * entry that links it is written.
 *
 * Fail records a permanent unit failure when the tables can no longer be
 * trusted. It receives Context and the error code, with the unit mutex held.
 *
 * Flush is for units whose table walks do not see the CPU caches, and is NULL
 * for units whose walks are coherent. When it is set, the builder passes every
 * range of table memory it writes to Flush, together with Context, before its
 * next call to Barrier or before it returns, whichever comes first. The ranges
 * are:
 * - the whole zeroed root (4 KiB << RootPageShift, in one call), when
 *   DMAIOMMUPageTableCreate succeeds,
 * - a zeroed table page (4 KiB), just before it is linked,
 * - the parent entry that links that table page (entrySize bytes),
 * - each leaf entry that is written or cleared (entrySize bytes).
 * Flush must write those bytes from the CPU caches to memory before it
 * returns. It has no return value, so it must not fail. With Flush set to
 * NULL, the builder writes the same entries and calls Barrier at the same
 * points as it does with a Flush hook.
 */
typedef struct DMAIOMMUPageTableConfig {
    void*                            Context;
    uint64_t                         UnitAddress;
    const DMAIOMMUPageTableFormat_t* Format;
    DMAIOMMUMemory_t*                Memory;
    uint64_t                         AddressLimit;
    uint64_t                         PhysicalLimit;
    void                             (*Barrier)(void);
    void                             (*Fail)(void* context, oserr_t status);
    void                             (*Flush)(void* context, const void* entries, size_t length);
} DMAIOMMUPageTableConfig_t;

/**
 * @brief Page table for one DMA address space.
 *
 * Root is the table at depth 0: 4 KiB << Format->RootPageShift bytes in one
 * block, with a physical address aligned to its own size. Pages tracks every
 * lower table page
 * linked beneath Root. They stay allocated until the whole table is destroyed,
 * because hardware may still walk them, and so that removing one mapping never
 * pulls out a path that another mapping uses. MappingCount counts the mapping
 * reservations on this table.
 */
typedef struct DMAIOMMUPageTable {
    const DMAIOMMUPageTableConfig_t* Unit;
    DMAIOMMUMemoryBlock_t            Root;
    list_t                           Pages;
    uint32_t                         MappingCount;
} DMAIOMMUPageTable_t;

/**
 * @brief Page table state of one mapping, embedded in a backend mapping record.
 *
 * SparePages holds the table pages set aside when the mapping was reserved, so
 * later leaf writes never run out of memory. It is empty once every leaf is
 * written, because the write then returns the pages it did not need to the
 * pool. A write that stopped early keeps them. InstalledBytes counts how many
 * bytes from the start of the mapping have leaf entries written. A stopped
 * write can then be rolled back, and a stopped clear can be retried.
 */
typedef struct DMAIOMMUPageTableMapping {
    const DMAIOMMUMappingConfig_t* Config;
    list_t                         SparePages;
    uint64_t                       InstalledBytes;
} DMAIOMMUPageTableMapping_t;

/**
 * @brief Callback run before each 4 KiB leaf entry is written or cleared.
 *
 * Returning OS_EOK lets the walk continue. Any other status stops the loop at
 * once and is passed back to the caller. Backends use this hook to check their
 * wait deadline and to stop early when the unit has failed.
 */
typedef oserr_t (*DMAIOMMUPageTablePoll_t)(void* context);

/**
 * @brief Allocates the root table of a new DMA address space.
 *
 * Hold the unit mutex. Pass a zeroed table and a unit whose Format, limits and
 * hooks are set. The format must have 2 to 6 levels, a RootPageShift of 0 to
 * DMA_IOMMU_PAGE_TABLE_MAX_ROOT_PAGE_SHIFT, valid EntrySize and LevelBits
 * values and all required callbacks. The walk must also cover the unit's
 * AddressLimit. A walk with Levels levels translates
 * 12 + LevelBits * Levels + RootPageShift address bits, so AddressLimit may
 * be at most 2^(12 + LevelBits * Levels + RootPageShift) - 1. A higher limit
 * would let two device addresses use the same entries.
 *
 * The root is allocated from the table memory pool as one block of
 * 4 KiB << RootPageShift bytes, and its physical address is aligned to that
 * size. Hardware that reads several root pages as one table takes the base
 * of that table from a register that ignores (or refuses) the low bits, so
 * the alignment is needed. Leaves table without a root if this fails.
 *
 * @param table Zeroed page table record to initialize.
 * @param unit  Unit configuration and table memory pool.
 * @return OS_EOK on success, OS_EINVALPARAMS for a missing or unsupported
 *         format or an AddressLimit the levels cannot cover, or the error of
 *         the table memory pool.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUPageTableCreate(
    _In_ DMAIOMMUPageTable_t*             table,
    _In_ const DMAIOMMUPageTableConfig_t* unit);

/**
 * @brief Returns every table page and the root to the table memory pool.
 *
 * Hold the unit mutex. Hardware must no longer walk this table, and every
 * mapping reservation must be released. On error this marks the unit failed
 * and leaves the remaining pages allocated, so the caller must keep table.
 *
 * @param table Page table to destroy.
 * @return OS_EOK on success, or the error from returning a page.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUPageTableDestroy(
    _In_ DMAIOMMUPageTable_t* table);

/**
 * @brief Checks a DMA mapping and reserves every table page it may need.
 *
 * Hold the unit mutex and pass a zeroed mapping record. Keep config valid and
 * unchanged until DMAIOMMUPageTableMappingRelease returns. Checks alignment,
 * address limits, transfer direction, page kind and the physical extents first. Then
 * reserves enough 4 KiB table pages for the worst case, where none of the
 * tables below the root exist yet. Later writes move pages from SparePages
 * into the table and never allocate. DMAIOMMUPageTableWriteLeaves returns the
 * pages that are left to the pool when it has written every leaf.
 *
 * On error nothing is counted in MappingCount and SparePages is empty, unless
 * returning the pages that were already reserved failed. Then the unit is
 * marked failed and those pages stay in SparePages, so check
 * DMAIOMMUPageTableMappingHoldsPages before freeing the enclosing record.
 *
 * @param table   Table of the DMA address space.
 * @param config  Device address range, direction and physical extents.
 * @param mapping Zeroed mapping state to fill in.
 * @return OS_EOK on success, OS_EINVALPARAMS for an invalid mapping,
 *         OS_EOVERFLOW if MappingCount is at its maximum, OS_EOOM if the
 *         worst case needs more pages than the pool holds or the pool runs
 *         out, or another pool error.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUPageTableMappingReserve(
    _In_ DMAIOMMUPageTable_t*           table,
    _In_ const DMAIOMMUMappingConfig_t* config,
    _In_ DMAIOMMUPageTableMapping_t*    mapping);

/**
 * @brief Returns the spare pages a mapping still holds and drops its reservation.
 *
 * Hold the unit mutex. Every leaf entry of this mapping must already be
 * cleared. A mapping holds spare pages here when it was never written, or when
 * its write stopped early or could not return them. On error the unit is marked
 * failed and the remaining pages stay in SparePages, so the caller must keep
 * mapping allocated.
 *
 * @param table   Page table where the mapping was reserved.
 * @param mapping Mapping to release.
 * @return OS_EOK on success, or the error from returning a page.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUPageTableMappingRelease(
    _In_ DMAIOMMUPageTable_t*        table,
    _In_ DMAIOMMUPageTableMapping_t* mapping);

/**
 * @brief Reports whether a mapping still holds spare table pages.
 *
 * @param mapping Mapping record to inspect.
 * @return true if SparePages holds at least one page, false if it is empty.
 */
static inline bool
DMAIOMMUPageTableMappingHoldsPages(
    _In_ const DMAIOMMUPageTableMapping_t* mapping)
{
    return mapping->SparePages.head != NULL;
}

/**
 * @brief Writes the leaf entries of a mapping in ascending device address order.
 *
 * Hold the unit mutex. Links missing tables from SparePages. Adds 4 KiB to
 * InstalledBytes after each leaf, so DMAIOMMUPageTableClearLeaves can roll
 * back a partial write. When this returns, the entries are written in memory
 * (and passed to Flush, if the unit has one). The backend must still run its
 * barrier and TLB invalidation before the hardware uses them.
 *
 * When every leaf is written, the pages left in SparePages go back to the
 * table memory pool. The linked tables stay until DMAIOMMUPageTableDestroy, so
 * the mapping can be cleared, and written to the same table again, without
 * them. A write that stops early keeps its spare pages. It cannot be continued:
 * clear the mapping before it is written again or released.
 *
 * If returning a spare page fails, the unit is marked failed and the remaining
 * pages stay in SparePages. Every leaf is written at that point and
 * InstalledBytes covers the whole mapping, so the caller must clear it like
 * any other failed write.
 *
 * @param table       Target page table.
 * @param mapping     Reserved mapping to install.
 * @param poll        Callback run before each leaf write.
 * @param pollContext Pointer passed to poll.
 * @return OS_EOK on success, OS_EEXISTS if a page is already mapped, any
 *         status other than OS_EOK from poll, OS_EUNKNOWN when the tables are
 *         damaged (which marks the unit failed), or the error from returning
 *         a spare page (which also marks the unit failed).
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUPageTableWriteLeaves(
    _In_ DMAIOMMUPageTable_t*        table,
    _In_ DMAIOMMUPageTableMapping_t* mapping,
    _In_ DMAIOMMUPageTablePoll_t     poll,
    _In_ void*                       pollContext);

/**
 * @brief Clears the written leaf entries, from the end of InstalledBytes to zero.
 *
 * Hold the unit mutex. Works backward one 4 KiB page at a time and lowers
 * InstalledBytes after each clear, so an interrupted unmap can be called again
 * and continues where it stopped. The backend must still invalidate the TLB
 * after the entries are cleared.
 *
 * @param table       Target page table.
 * @param mapping     Mapping whose written prefix is cleared.
 * @param poll        Callback run before each leaf clear.
 * @param pollContext Pointer passed to poll.
 * @return OS_EOK when InstalledBytes reaches zero, any status other than
 *         OS_EOK from poll, or OS_EUNKNOWN when the tables are damaged (which
 *         marks the unit failed).
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUPageTableClearLeaves(
    _In_ DMAIOMMUPageTable_t*        table,
    _In_ DMAIOMMUPageTableMapping_t* mapping,
    _In_ DMAIOMMUPageTablePoll_t     poll,
    _In_ void*                       pollContext);

/**
 * @brief Reads the leaf entry for deviceAddress without changing the table.
 *
 * Hold the unit mutex. Walks the CPU's view of the tables from Root down to
 * the leaf table and returns the leaf entry as the format wrote it. It
 * allocates nothing, writes and links nothing, calls neither Barrier nor
 * Flush, and never marks the unit failed. A backend uses it to tell a missing
 * mapping from a missing permission when it reads its fault records.
 *
 * *entryOut is DMA_IOMMU_PAGE_TABLE_EMPTY when no leaf is installed: the leaf
 * entry is empty, or an entry on the way is empty because no table was ever
 * linked there.
 *
 * @param table         Page table of the DMA address space.
 * @param deviceAddress Device address to look up. Only its page is used.
 * @param entryOut      Receives the leaf entry. Set to
 *                      DMA_IOMMU_PAGE_TABLE_EMPTY on every error.
 * @return OS_EOK when the walk reached the leaf or an empty entry on the way,
 *         OS_EINVALPARAMS when deviceAddress is above the unit's AddressLimit,
 *         or OS_EUNKNOWN when an entry on the way is neither empty nor a link
 *         to a table inside the table memory pool. That damage is logged, and
 *         the unit is not marked failed.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUPageTableReadLeaf(
    _In_  const DMAIOMMUPageTable_t* table,
    _In_  uint64_t                   deviceAddress,
    _Out_ uint64_t*                  entryOut);

#endif //!__DMA_IOMMU_PAGE_TABLE_H__
