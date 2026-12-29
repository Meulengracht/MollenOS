/**
 * Copyright 2019, Philip Meulengracht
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
 * MMU Interface
 * - Virtual address space setup, page table manipulation, TLB invalidation,
 *   instruction-cache synchronization, and user-memory copying.
 */

#ifndef __VALI_ARCH_MMU_H__
#define __VALI_ARCH_MMU_H__

#include <os/osdefs.h>
#include <component/memory.h>
#include <vboot/vboot.h>

DECL_STRUCT(MemorySpace);

/**
 * @brief Memory layout parameters reported by the architecture during boot.
 */
typedef struct PlatformMemoryConfiguration {
    SystemMemoryMap_t MemoryMap;
    size_t            PageSize;
    int               MemoryMaskCount;
    size_t            MemoryMasks[MEMORY_MASK_COUNT];
    // Lowest physical address that boot memory and the page allocator may use.
    // RAM below it stays with firmware. Must be a multiple of PageSize, or 0
    // when the architecture keeps no RAM back.
    paddr_t           FirstAllocatableAddress;
} PlatformMemoryConfiguration_t;

/**
 * @brief Physical RAM pool set aside at boot for DMA devices.
 *
 * Some devices cannot reach all system RAM or lack hardware cache syncing
 * with the CPU. The architecture selects one contiguous pool before normal
 * allocators run and applies matching CPU cache rules (Cached) first.
 */
typedef struct PlatformDevicePool {
    paddr_t Base;
    size_t  Length;
    bool    Cached;
} PlatformDevicePool_t;

/**
 * @brief Describes one physical-to-virtual boot mapping.
 */
typedef struct PlatformMemoryMapping {
    paddr_t PhysicalBase;
    vaddr_t VirtualBase;
    size_t  Length;
} PlatformMemoryMapping_t;

/**
 * @brief Reports the kernel virtual memory layout and page size.
 *
 * @param configuration Output structure populated with map ranges and page size.
 */
KERNELAPI void KERNELABI
ArchMmuGetConfiguration(
    _Out_ PlatformMemoryConfiguration_t* configuration);

/**
 * @brief Returns the physical device memory pool chosen for this boot.
 *
 * Call only after kernel logging is ready. Early boot code may select the pool
 * before logging exists, so this function logs any failure reason once. Output
 * is unchanged on failure.
 *
 * @param poolOut Receives the pool base, size, and cache setting.
 * @return OS_EOK on success, OS_ENOENT if no RAM fits, or the selection error.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuGetDevicePool(
    _Out_ PlatformDevicePool_t* poolOut);

/**
 * @brief Loads and activates the kernel address space.
 *
 * Prepares firmware memory mappings and switches to the final kernel virtual
 * address space before returning.
 *
 * @param memorySpace     Kernel memory space structure.
 * @param bootInformation Boot parameters including memory mappings.
 * @param kernelMappings  Array of boot mappings terminated by a zero entry.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuLoadKernel(
    _In_ MemorySpace_t*           memorySpace,
    _In_ struct VBoot*            bootInformation,
    _In_ PlatformMemoryMapping_t* kernelMappings);

/**
 * @brief Clones mappings from parent into child.
 *
 * Clones only kernel mappings when inherit is 0, and userspace mappings too
 * when inherit is non-zero. Thread-specific regions are never cloned.
 *
 * @param parent  Source memory space.
 * @param child   Destination memory space.
 * @param inherit Non-zero to copy userspace mappings as well.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuCloneVirtualSpace(
    _In_ MemorySpace_t* parent,
    _In_ MemorySpace_t* child,
    _In_ int            inherit);

/**
 * @brief Destroys page-table resources for a memory space.
 *
 * @param memorySpace Memory space to tear down.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuDestroyVirtualSpace(
    _In_ MemorySpace_t* memorySpace);

/**
 * @brief Switches the calling CPU to the given memory space.
 *
 * @param memorySpace Memory space to activate.
 */
KERNELAPI void KERNELABI
ArchMmuSwitchMemorySpace(
    _In_ MemorySpace_t* memorySpace);

/**
 * @brief Reads page attributes for a contiguous virtual range.
 *
 * @param memorySpace        Memory space to query.
 * @param startAddress       Starting virtual address.
 * @param pageCount          Number of pages to inspect.
 * @param attributeValuesOut Array of at least pageCount elements.
 * @param pagesRetrievedOut  Receives the number of attributes populated.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuGetPageAttributes(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  int            pageCount,
    _Out_ unsigned int*  attributeValuesOut,
    _Out_ int*           pagesRetrievedOut);

/**
 * @brief Updates page attributes for a contiguous virtual range.
 *
 * @param memorySpace     Memory space to update.
 * @param startAddress    Starting virtual address.
 * @param pageCount       Number of pages to update.
 * @param attributes      On input, attributes to apply. On output, previous attributes.
 * @param pagesUpdatedOut Receives the number of updated pages.
 * @return OS_EOK if all pages were updated, or OS_EINCOMPLETE otherwise.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuUpdatePageAttributes(
    _In_    MemorySpace_t* memorySpace,
    _In_    vaddr_t        startAddress,
    _In_    int            pageCount,
    _InOut_ unsigned int*  attributes,
    _Out_   int*           pagesUpdatedOut);

/**
 * @brief Commits backing physical pages for reserved virtual pages.
 *
 * @param memorySpace       Memory space to update.
 * @param startAddress      Starting virtual address.
 * @param physicalAddresses Physical addresses for each page.
 * @param pageCount         Number of pages to commit.
 * @param pagesCommittedOut Receives the number of committed pages.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuCommitVirtualPage(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  const paddr_t* physicalAddresses,
    _In_  int            pageCount,
    _Out_ int*           pagesCommittedOut);

/**
 * @brief Maps a contiguous physical range into a virtual range.
 *
 * @param memorySpace          Memory space to update.
 * @param startAddress         Starting virtual address.
 * @param physicalStartAddress Starting physical address.
 * @param pageCount            Number of pages to map.
 * @param attributes           MAPPING_* attribute flags.
 * @param pagesUpdatedOut      Receives the number of mapped pages.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuSetContiguousVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  paddr_t        physicalStartAddress,
    _In_  int            pageCount,
    _In_  unsigned int   attributes,
    _Out_ int*           pagesUpdatedOut);

/**
 * @brief Reserves virtual page table entries without committing physical RAM.
 *
 * @param memorySpace      Memory space to update.
 * @param startAddress     Starting virtual address.
 * @param pageCount        Number of pages to reserve.
 * @param attributes       MAPPING_* attribute flags.
 * @param pagesReservedOut Receives the number of reserved pages.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuReserveVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  int            pageCount,
    _In_  unsigned int   attributes,
    _Out_ int*           pagesReservedOut);

/**
 * @brief Maps an array of physical pages into a contiguous virtual range.
 *
 * @param memorySpace           Memory space to update.
 * @param startAddress          Starting virtual address.
 * @param physicalAddressValues Physical addresses (pageCount entries).
 * @param pageCount             Number of pages to map.
 * @param attributes            MAPPING_* attribute flags.
 * @param pagesUpdatedOut       Receives the number of mapped pages.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuSetVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  const paddr_t* physicalAddressValues,
    _In_  int            pageCount,
    _In_  unsigned int   attributes,
    _Out_ int*           pagesUpdatedOut);

/**
 * @brief Fills one physical page of RAM with zeros before publication.
 *
 * With MAPPING_NOCACHE set, zeros are flushed to RAM and no cache holds lines
 * for the page when this returns. Does not sleep. The caller must be the only
 * user of the page.
 *
 * @param frame Page-aligned physical address of a RAM page.
 * @param flags MAPPING_* flags (only MAPPING_NOCACHE is inspected).
 * @return OS_EOK when zeroed, or an error if nothing was written.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuZeroFrame(
    _In_ paddr_t      frame,
    _In_ unsigned int flags);

/**
 * @brief Unmaps virtual pages and optionally returns freeable physical frames.
 *
 * @param memorySpace            Memory space to update.
 * @param startAddress           Starting virtual address.
 * @param pageCount              Number of pages to unmap.
 * @param freedAddresses         Optional array receiving freeable physical frames.
 *                               Pass NULL if frames are not needed (count is 0).
 * @param freedAddressesCountOut Receives the number of entries written to freedAddresses.
 * @param pagesClearedOut        Receives the number of unmapped pages.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuClearVirtualPages(
    _In_     MemorySpace_t* memorySpace,
    _In_     vaddr_t        startAddress,
    _In_     int            pageCount,
    _In_Opt_ paddr_t*       freedAddresses,
    _Out_    int*           freedAddressesCountOut,
    _Out_    int*           pagesClearedOut);

/**
 * @brief Translates a range of virtual addresses to physical addresses.
 *
 * Preserves the page offset of the first address in the first output entry.
 *
 * @param memorySpace           Memory space to inspect.
 * @param startAddress          Starting virtual address.
 * @param pageCount             Number of pages to translate.
 * @param physicalAddressValues Output array of at least pageCount elements.
 * @param pagesRetrievedOut     Receives the number of translated entries.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuVirtualToPhysical(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  int            pageCount,
    _Out_ paddr_t*       physicalAddressValues,
    _Out_ int*           pagesRetrievedOut);

/**
 * @brief Invalidates TLB entries for a virtual range, or the entire TLB when
 * start is NULL.
 *
 * Used for translation shootdowns, including mappings that are already absent.
 * Implementations must not dereference or data-cache-maintain the range.
 *
 * @param start  Starting virtual address, or NULL to flush the whole TLB.
 * @param length Number of bytes to invalidate when start is non-NULL.
 */
KERNELAPI void KERNELABI
ArchMmuInvalidateTlb(
    _In_Opt_ void*  start,
    _In_Opt_ size_t length);

/**
 * @brief Makes written memory behind a mapped range ready for execution.
 *
 * Cleans data caches and invalidates instruction caches where hardware does not
 * keep them coherent. Unmapped pages are skipped. The caller must prevent
 * concurrent mapping changes (for userspace, hold UserCopyLock).
 *
 * @param memorySpace Memory space containing the mapping (need not be active).
 * @param address     First byte of the range (need not be page aligned).
 * @param length      Number of bytes (0 is a no-op).
 */
KERNELAPI void KERNELABI
ArchMmuSyncCode(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         length);

/**
 * @brief Copies user memory from the active memory space into kernel memory.
 *
 * The caller must validate that the full range lies in userspace. Bytes copied
 * before a failure remain in destination, so the caller must clear it on error.
 *
 * @param destination Kernel destination buffer.
 * @param source      Validated user source address.
 * @param length      Number of bytes to copy.
 * @param mayFill     True if reserved pages may be demand-filled (may sleep).
 *                    Must be false with interrupts off or UserCopyLock held.
 * @return OS_EOK, or OS_EINVALPARAMS if a page could not be used.
 */
KERNELAPI oserr_t KERNELABI
ArchCopyFromUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length,
    _In_  bool        mayFill);

/**
 * @brief Copies kernel memory into user memory in the active memory space.
 *
 * Follows the same rules as ArchCopyFromUser in the reverse direction.
 *
 * @param destination Validated user destination address.
 * @param source      Kernel source buffer.
 * @param length      Number of bytes to copy.
 * @param mayFill     True if reserved pages may be demand-filled.
 * @return OS_EOK, or OS_EINVALPARAMS if a page could not be used.
 */
KERNELAPI oserr_t KERNELABI
ArchCopyToUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length,
    _In_  bool        mayFill);

#endif //!__VALI_ARCH_MMU_H__
