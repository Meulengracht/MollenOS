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
 * IOMMU Table Memory Interface
 * Manages a pre-allocated pool of 4 KiB pages ("arena") for one IOMMU unit.
 * An IOMMU backend allocates the page tables, device tables and command or
 * event queues of its hardware from this pool, so DMA mapping operations
 * never depend on the general kernel heap. The backend picks the pool size.
 */

#ifndef __DMA_IOMMU_MEMORY_H__
#define __DMA_IOMMU_MEMORY_H__

#include <component/memory.h>

DECL_STRUCT(MemorySpace);

// Every page of the pool is 4 KiB.
#define DMA_IOMMU_MEMORY_PAGE_SIZE 4096U

// The largest pool, in pages and in bytes. The pool records the page count of
// each block in a uint16_t and marks the interior pages of a block with
// UINT16_MAX (see BlockPages). A block, and so the whole pool, can therefore
// hold at most UINT16_MAX - 1 pages. That is 65534 pages, just under 256 MiB.
#define DMA_IOMMU_MEMORY_MAX_PAGES (UINT16_MAX - 1U)
#define DMA_IOMMU_MEMORY_MAX_SIZE  ((size_t)DMA_IOMMU_MEMORY_MAX_PAGES * DMA_IOMMU_MEMORY_PAGE_SIZE)

// Lifecycle states for an IOMMU table memory pool.
enum DMAIOMMUMemoryState {
    DMAIOMMUMemoryEmpty,     // Zeroed record before initialization or after full cleanup.
    DMAIOMMUMemoryPreparing, // Setup is underway. Partial resources stay attached for Destroy.
    DMAIOMMUMemoryReady,     // Mapped, zeroed, and ready to hand out table pages.
    DMAIOMMUMemoryClosing,   // Teardown is underway. New allocations are refused.
    DMAIOMMUMemoryFailed     // Internal error latched. Pages stay allocated forever for safety.
};

/**
 * @brief One contiguous chunk of IOMMU table pages.
 *
 * Length is always a multiple of 4 KiB. Treat a live block as read-only and
 * stop using any copy of it once DMAIOMMUMemoryFree succeeds.
 */
typedef struct DMAIOMMUMemoryBlock {
    paddr_t PhysicalAddress;
    void*   VirtualAddress;
    size_t  Length;
} DMAIOMMUMemoryBlock_t;

/**
 * @brief Pre-allocated table memory pool for a single IOMMU unit.
 *
 * Callers must hold the hardware unit's mutex around every operation on this
 * struct. Allocation holds the underlying device-memory range, while Mapping
 * and Space describe the kernel virtual view of those same pages.
 *
 * FreePages tracks available page ranges. BlockPages mirrors every page in the
 * pool to validate frees: the first page of an active block stores its page
 * count, interior pages hold a sentinel value, and free pages are zero. If any
 * internal check fails, State moves to DMAIOMMUMemoryFailed and the pool stays
 * locked forever so hardware can never read freed RAM.
 */
typedef struct DMAIOMMUMemory {
    enum DMAIOMMUMemoryState      State;
    struct SystemMemoryAllocation Allocation;
    MemorySpace_t*                Space;
    vaddr_t                       Mapping;
    MemoryStack_t                 FreePages;
    void*                         Storage;
    uint16_t*                     BlockPages;
    size_t                        PageCount;
    size_t                        BlockCount;
} DMAIOMMUMemory_t;

/**
 * @brief Allocates and maps a bounded table memory pool for an IOMMU unit.
 *
 * Hold the unit mutex and pass a zeroed memory struct. length is rounded up to
 * a multiple of 4 KiB and cannot exceed DMA_IOMMU_MEMORY_MAX_SIZE. Every page
 * in the pool must lie at or below physicalLimit (inclusive), and the host
 * kernel must run with 4 KiB pages. The virtual mapping uses the device-memory
 * pool's cache policy, disallows execution, and is zeroed before returning
 * OS_EOK.
 *
 * @param memory        Zeroed table memory pool to initialize.
 * @param length        Requested size in bytes (1 to DMA_IOMMU_MEMORY_MAX_SIZE).
 * @param physicalLimit Highest physical address the IOMMU hardware can reach.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid arguments, OS_EBUSY if
 *         already initialized, OS_ENOTSUPPORTED if page sizes or physicalLimit
 *         cannot be met, or a memory allocation/mapping error. Partial work
 *         stays recorded in memory so DMAIOMMUMemoryDestroy can clean it up,
 *         unless an internal consistency check enters DMAIOMMUMemoryFailed and
 *         returns OS_EUNKNOWN.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUMemoryInitialize(
    _In_ DMAIOMMUMemory_t* memory,
    _In_ size_t            length,
    _In_ uint64_t          physicalLimit);

/**
 * @brief Allocates and zeroes a contiguous block of table pages.
 *
 * Hold the unit mutex. length is rounded up to 4 KiB pages, and alignment
 * applies to PhysicalAddress (0 means 4 KiB alignment, otherwise a power of two).
 * Do not pass a blockOut that already holds an unfreed block, or its reference
 * will be overwritten. blockOut stays untouched on failure.
 *
 * @param memory    Initialized pool in DMAIOMMUMemoryReady state.
 * @param length    Number of bytes needed (1 to the size of the pool).
 * @param alignment Required physical alignment in bytes, or 0 for one page.
 * @param blockOut  Receives the physical address, virtual address, and rounded length.
 * @return OS_EOK on success, OS_EINVALPARAMS for bad parameters or a length
 *         larger than the pool, OS_EOOM when no contiguous span fits, OS_EBUSY
 *         if the pool is not Ready, OS_ECANCELLED if the pool is Failed, or
 *         OS_EUNKNOWN if a corrupted free list is detected (which latches
 *         DMAIOMMUMemoryFailed).
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUMemoryAllocate(
    _In_  DMAIOMMUMemory_t*      memory,
    _In_  size_t                 length,
    _In_  size_t                 alignment,
    _Out_ DMAIOMMUMemoryBlock_t* blockOut);

/**
 * @brief Returns a table block to the pool once hardware has stopped reading it.
 *
 * Hold the unit mutex. Before calling this, the driver must finish any device
 * disconnects and TLB or cache invalidations so the IOMMU can no longer touch
 * these pages. Never allocates memory or talks to hardware. Clears block on
 * success, or leaves it unchanged on error.
 *
 * @param memory Initialized pool in DMAIOMMUMemoryReady state.
 * @param block  Previously allocated block to return. Zeroed on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for an unknown, misaligned, or
 *         already freed block, OS_EBUSY if not Ready, OS_ECANCELLED if Failed,
 *         or OS_EUNKNOWN on internal metadata corruption.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUMemoryFree(
    _In_    DMAIOMMUMemory_t*      memory,
    _InOut_ DMAIOMMUMemoryBlock_t* block);

/**
 * @brief Unmaps and releases the table memory pool during unit teardown.
 *
 * Hold the unit mutex and ensure hardware is disconnected first. A zeroed
 * record succeeds right away. Returns OS_EBUSY if blocks are still allocated,
 * or OS_ECANCELLED if the pool is in DMAIOMMUMemoryFailed (leaving resources
 * pinned). If unmapping or releasing physical pages fails, unfinished state
 * stays in memory so the caller can retry later. Clears memory on success.
 *
 * @param memory Pool to tear down.
 * @return OS_EOK on success, OS_EINVALPARAMS if memory is NULL, OS_EBUSY if
 *         blocks remain allocated, OS_ECANCELLED if Failed, or the unmap/free
 *         error on a partial teardown.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUMemoryDestroy(
    _In_ DMAIOMMUMemory_t* memory);

#endif //!__DMA_IOMMU_MEMORY_H__
