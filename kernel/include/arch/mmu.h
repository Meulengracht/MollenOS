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
 *
 * MMU Interface
 * - Contains a glue layer to access hardware functionality
 *   that all sub-layers / architectures must conform to
 */
#ifndef __SYSTEM_MMU_INTEFACE_H__
#define __SYSTEM_MMU_INTEFACE_H__

#include <os/osdefs.h>
#include <component/memory.h>
#include <vboot/vboot.h>

DECL_STRUCT(MemorySpace);

typedef struct PlatformMemoryConfiguration {
    SystemMemoryMap_t MemoryMap;
    size_t            PageSize;
    int               MemoryMaskCount;
    size_t            MemoryMasks[MEMORY_MASK_COUNT];
} PlatformMemoryConfiguration_t;

/**
 * @brief Physical RAM pool set aside at boot for DMA devices.
 *
 * Some devices cannot reach all system RAM or lack hardware cache syncing
 * with the CPU. The architecture selects one contiguous pool before normal
 * allocators run and sets up matching CPU cache rules (Cached) first.
 */
typedef struct PlatformDevicePool {
    paddr_t Base;
    size_t  Length;
    bool    Cached;
} PlatformDevicePool_t;

typedef struct PlatformMemoryMapping {
    paddr_t PhysicalBase;
    vaddr_t VirtualBase;
    size_t  Length;
} PlatformMemoryMapping_t;

/**
 * What a physical range holds, as ArchFirmwareClassifyMemory tells it.
 */
enum FirmwareMemoryClass {
    // Device registers, or a range that no memory map entry lists.
    FirmwareMemoryClassDevice,
    // RAM that firmware keeps for itself and may share with AML: ACPI tables,
    // ACPI NVS, and Reserved memory map entries that allow caching.
    FirmwareMemoryClassFirmwareRam,
    // RAM the kernel uses or hands out: free RAM, the device pool, and RAM
    // that holds the kernel and the data the loader left for it.
    FirmwareMemoryClassKernelRam
};

/**
 * Tells whether a memory map entry decided the class of a range.
 */
enum FirmwareMemoryVisibility {
    // No entry lists the range, or the architecture keeps no memory map.
    FirmwareMemoryVisibilityNone,
    // EntryAddress, EntryType and EntryAttributes describe the entry.
    FirmwareMemoryVisibilityMemoryMap
};

/**
 * The answer of ArchFirmwareClassifyMemory for one physical range.
 *
 * Class and MappingFlags are the answer itself. The entry fields name the
 * memory map entry that decided it, so a caller that refuses the range can
 * log the entry. When the hook refuses the range, it still fills the entry
 * fields with the piece of the range that caused the refusal.
 */
struct FirmwareMemoryClassification {
    enum FirmwareMemoryClass      Class;
    // The cache and device flags a mapping of the range must use: 0 (cached
    // Normal memory), MAPPING_NOCACHE (uncached Normal memory) or
    // MAPPING_DEVICE | MAPPING_NOCACHE (Device memory).
    unsigned int                  MappingFlags;
    enum FirmwareMemoryVisibility Listing;
    // Physical start of the piece of the range the entry holds.
    uint64_t                      EntryAddress;
    // enum VBootMemoryType of the entry.
    unsigned int                  EntryType;
    // The VBOOT_MEMORY_* attribute bits of the entry.
    uint64_t                      EntryAttributes;
};

/**
 * @brief Tells what a physical range holds and how it must be mapped.
 *
 * Callers:
 * - ACPICA's kernel OS layer (osvalikmem.c) takes MappingFlags for every
 *   range it maps and ignores Class.
 * - FirmwareMemoryMap maps a range for the caller with MappingFlags, and
 *   refuses FirmwareMemoryClassKernelRam.
 * - RegisterSystemDeviceIo refuses a memory range that is not
 *   FirmwareMemoryClassDevice.
 *
 * Each architecture decides which ranges it accepts. On some architectures,
 * two mappings of the same memory with different cache settings can return
 * stale data. There MappingFlags must match the cache settings that the
 * kernel and firmware already use for that memory, and a range whose
 * settings can't be told is refused. A range that holds two kinds of memory
 * that can't share one mapping (RAM and device registers) is refused. A
 * range of RAM that is partly FirmwareMemoryClassKernelRam is answered as
 * FirmwareMemoryClassKernelRam.
 *
 * Memory initialization must have completed. The range must not be empty,
 * must be page aligned, and the caller must already have checked it for
 * overflow.
 *
 * @param physical          The physical address of the first page.
 * @param length            The number of bytes, a multiple of the page size.
 * @param classificationOut Receives the answer. On refusal only Listing and
 *                          the entry fields are set.
 * @return OS_EOK, or an error if the range can't be mapped safely. A refusal
 *         that comes from the memory map logs one warning.
 */
KERNELAPI oserr_t KERNELABI
ArchFirmwareClassifyMemory(
    _In_  uint64_t                             physical,
    _In_  size_t                               length,
    _Out_ struct FirmwareMemoryClassification* classificationOut);

/**
 * @brief Retrieves the virtual memory layout for the kernel that will be consulted when
 * initiating memory regions for the kernel region, userspace region and TLS region.
 *
 * @param memoryMap   [In]  A pointer to the memory map storage
 * @param pageSizeOut [Out] A pointer to storage for the page-size in bytes for the platform.
 */
KERNELAPI void KERNELABI
MmuGetMemoryConfiguration(
        _In_ PlatformMemoryConfiguration_t* configuration);

/**
 * @brief Return the physical device memory pool chosen for this boot.
 *
 * Call this only after kernel logging is ready. Early boot code may pick the
 * pool before logging exists, so this function logs any failure reason once
 * and callers should avoid logging the same error again. Output stays
 * unchanged on error.
 *
 * @param poolOut Receives the selected pool base, size, and cache setting.
 * @return OS_EOK on success, OS_ENOENT if no RAM fits, or the boot selection error.
 */
KERNELAPI oserr_t KERNELABI
MmuGetDevicePool(
    _Out_ PlatformDevicePool_t* poolOut);

/**
 * @brief Loads the kernel addressing space. It is expected that this function loads the virtual
 * addressing space and prepares mappings for the memory mappings of the Firmware type. When this
 * function returns the new (and final) virtual addressing space must be in effect. It is not expected
 * the memory map be accessible after the swap (it does not need to be mapped in).
 *
 * @param memorySpace        [In] A pointer to the kernel memory space structure.
 * @param bootInformation    [In] A pointer to the boot parameters (including memory mappings).
 * @param kernelMappings     [In]
 * @return                     Status of the initialization.
 */
KERNELAPI oserr_t KERNELABI
MmuLoadKernel(
        _In_ MemorySpace_t*           memorySpace,
        _In_ struct VBoot*            bootInformation,
        _In_ PlatformMemoryMapping_t* kernelMappings);

/**
 * @brief Clones the mappings of the parent into child to prepare it for execution. This does
 * only clone kernel mappings if inherit is set to 0. If inherit is set to 1 the userspace mappings
 * are cloned as well. Any thread-specific regions must not be cloned.
 *
 * @param parent  [In] The memoryspace to clone from
 * @param child   [In] The memoryspace to clone to
 * @param inherit [In] Whether userspace mappings should be inheritted.
 * @return             Status of the cloning.
 */
KERNELAPI oserr_t KERNELABI
MmuCloneVirtualSpace(
        _In_ MemorySpace_t* parent,
        _In_ MemorySpace_t* child,
        _In_ int            inherit);

/**
 * @brief
 *
 * @return
 */
KERNELAPI oserr_t KERNELABI
MmuDestroyVirtualSpace(
        _In_ MemorySpace_t* memorySpace);

/**
 * @brief Switches the current memory space out with the given memory space. This
 * will cause a total TLB flush.
 *
 * @param MemorySpace [In]
 */
KERNELAPI void KERNELABI
ArchMmuSwitchMemorySpace(
        _In_ MemorySpace_t* memorySpace);

/**
 * @brief Retrieves memory attributes for the number of virtual address provided. The array
 * of attribute values provided must be large enough to hold the number of pages requested.
 *
 * @param MemorySpace     [In]
 * @param VirtualAddress  [In]
 * @param PageCount       [In]
 * @param AttributeValues [In]
 * @param PagesRetrieved  [Out]
 * 
 * @return Status of the page attribute lookup.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuGetPageAttributes(
        _In_  MemorySpace_t*,
        _In_  vaddr_t,
        _In_  int,
        _In_  unsigned int*,
        _Out_ int*);

/**
 * @brief Changes memory attributes for the number of virtual address provided. The
 * attributes will be set the same for all pages requested.
 *
 * @param MemorySpace    [In]
 * @param VirtualAddress [In]
 * @param PageCount      [In]
 * @param Attributes     [In]  Replaces the attributes here with the previous attributes 
 * @param PagesUpdated   [Out]
 * 
 * @return OS_EOK if operation was fully completed, otherwise OsIncomplete
 */
KERNELAPI oserr_t KERNELABI
ArchMmuUpdatePageAttributes(
        _In_  MemorySpace_t*,
        _In_  vaddr_t,
        _In_  int,
        _In_  unsigned int*,
        _Out_ int*);

/**
 * @brief Update the underlying mapping for a single page at the virtual address given.
 *
 * @param MemorySpace           [In]
 * @param VirtualAddress        [In]
 * @param PhysicalAddressValues [In]
 * @param PageCount             [In]
 * @param PagesComitted         [Out]
 * 
 * @return Status of the address mapping update.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuCommitVirtualPage(
        _In_  MemorySpace_t* memorySpace,
        _In_  vaddr_t        startAddress,
        _In_  const paddr_t* physicalAddresses,
        _In_  int            pageCount,
        _Out_ int*           pagesComittedOut);

/**
 * @brief Creates @PageCount number of virtual memory mappings that correspond to the
 * physical address given.
 *
 * @param MemorySpace          [In]
 * @param VirtualAddress       [In]
 * @param PhysicalStartAddress [In]
 * @param PageCount            [In]
 * @param Flags                [In]
 * @param PagesUpdated         [Out]
 * 
 * @return Status of the address mapping creation.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuSetContiguousVirtualPages(
        _In_  MemorySpace_t*,
        _In_  vaddr_t,
        _In_  paddr_t,
        _In_  int,
        _In_  unsigned int,
        _Out_ int*);

/**
 * @brief Reserves @PageCount number of virtual memory mappings.
 *
 * @param MemorySpace          [In]
 * @param VirtualAddress       [In]
 * @param PageCount            [In]
 * @param Flags                [In]
 * @param PagesReserved        [Out]
 * 
 * @return Status of the address mapping reservation.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuReserveVirtualPages(
        _In_  MemorySpace_t*,
        _In_  vaddr_t,
        _In_  int,
        _In_  unsigned int,
        _Out_ int*);

/**
 * @brief Creates @PageCount number of virtual memory mappings that correspond to the
 * array of physical mappings given. The array provided must be large enough to
 * fit the requested number of mappings.
 *
 * @param MemorySpace           [In]
 * @param VirtualAddress        [In]
 * @param PhysicalAddressValues [In]
 * @param PageCount             [In]
 * @param Flags                 [In]
 * @param PagesUpdated          [Out]
 * 
 * @return Status of the address mapping creation.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuSetVirtualPages(
        _In_  MemorySpace_t*           memorySpace,
        _In_  vaddr_t         startAddress,
        _In_  const paddr_t* physicalAddressValues,
        _In_  int                      pageCount,
        _In_  unsigned int             attributes,
        _Out_ int*                     pagesUpdatedOut);

/**
 * @brief Removes <pageCount> number of virtual memory mappings, the physical pages that are available for freeing
 * will be returned in <freedAddresses> array.
 *
 * @param memorySpace            [In]  The memory space to perform the unmapping in.
 * @param startAddress           [In]  The start address from where to unmap from.
 * @param pageCount              [In]  The number of pages that should be unmapped.
 * @param freedAddresses         [In]  An array of size <pageCount> that will hold all freed physical addresses.
 *                                     This array can contain less elements than the value returned in <pagesClearedOut>
 *                                     if some of the physical pages were marked as non-freeable.
 * @param freedAddressesCountOut [Out] The number of valid entries in <freedAddresses>.
 * @param pagesClearedOut        [Out] The number of pages that was unmapped
 * 
 * @return Status of the address mapping removal.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuClearVirtualPages(
        _In_  MemorySpace_t*     memorySpace,
        _In_  vaddr_t   startAddress,
        _In_  int                pageCount,
        _In_  paddr_t* freedAddresses,
        _Out_ int*               freedAddressesCountOut,
        _Out_ int*               pagesClearedOut);

/**
 * @brief Converts a range of virtual addresses to physical addresses. The number of
 * pages requested converted must be able to fit in to the PhysicalAddress array.
 * Offset of the first page will be preserved in the translation.
 *
 * @param MemorySpace           [In]
 * @param VirtualAddress        [In]
 * @param PageCount             [In]
 * @param PhysicalAddressValues [In]
 * @param PagesRetrieved        [Out]
 * 
 * @return Status of the address space translation.
 */
KERNELAPI oserr_t KERNELABI
ArchMmuVirtualToPhysical(
        _In_  MemorySpace_t*,
        _In_  vaddr_t,
        _In_  int,
        _In_  paddr_t*,
        _Out_ int*);

/**
 * @brief Copies user memory from the active memory space into kernel memory.
 *
 * The caller must hold UserCopyLock and must have checked that the whole range
 * is committed and readable user RAM. Faults are not handled here.
 *
 * @param destination Kernel buffer to copy into.
 * @param source      User address to copy from. Must already be checked.
 * @param length      Number of bytes to copy.
 */
KERNELAPI void KERNELABI
ArchCopyFromUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length);

/**
 * @brief Copies kernel memory into user memory in the active memory space.
 *
 * The caller must hold UserCopyLock and must have checked that the whole range
 * is committed and writable user RAM. Faults are not handled here.
 *
 * @param destination User address to copy into. Must already be checked.
 * @param source      Kernel buffer to copy from.
 * @param length      Number of bytes to copy.
 */
KERNELAPI void KERNELABI
ArchCopyToUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length);

#endif //!__SYSTEM_MMU_INTEFACE_H__
