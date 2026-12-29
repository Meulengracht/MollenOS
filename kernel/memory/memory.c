/**
 * Copyright 2021, Philip Meulengracht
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
 * Memory Initialization Functions
 *   - Implements helpers and utility functions with the MemoryInitialize.
 */

#define __TRACE

#define __need_quantity
#define __need_minmax
#include <assert.h>
#include <arch/mmu.h>
#include <os/types/deviceio.h>
#include <os/volatile.h>
#include <os/tls.h>
#include <debug.h>
#include <component/memory.h>
#include <heap.h>
#include <limits.h>
#include <machine.h>

#define KERNEL_MAPPING_PAGECOUNT 2

struct MemoryBootContext {
    // keep identity mappings, so we can remap them afterwards
    // we need 5 for memory masks, and 1 for GA
    PlatformMemoryMapping_t IdentityMappings[MEMORY_MASK_COUNT + 1];
    uintptr_t               BootMemoryAddress;
    int                     BootMemoryEnabled;
    uintptr_t               BootMemoryStart;
    size_t                  AllocatorStorageSize[MEMORY_MASK_COUNT];
    // Available RAM below this address is never used for boot memory or
    // given to the page allocator (FirstAllocatableAddress of the platform).
    paddr_t                 FirstAllocatableAddress;
    // Physical range set aside for devices; zero length when there is none.
    paddr_t                 DevicePoolBase;
    size_t                  DevicePoolLength;
    bool                    DevicePoolCached;
};

static PlatformMemoryMapping_t* g_kernelMappings        = NULL;
static int                      g_kernelMappingIndex    = 0;
static int                      g_kernelMappingCapacity = 0;

// static methods in this file
static oserr_t __AllocateIdentity(struct MemoryBootContext*, size_t, void**);

static void
__PrintMemoryUsage(void) {
    size_t maxBlocks       = READ_VOLATILE(GetMachine()->NumberOfMemoryBlocks);
    size_t freeBlocks      = READ_VOLATILE(GetMachine()->NumberOfFreeMemoryBlocks);
    size_t allocatedBlocks = maxBlocks - freeBlocks;
    size_t memoryInUse     = ((size_t)allocatedBlocks * (size_t)GetMemorySpacePageSize());

    DEBUG("Memory in use %" PRIuIN " Bytes", memoryInUse);
    DEBUG("Block status %" PRIuIN "/%" PRIuIN, allocatedBlocks, maxBlocks);
}

static size_t
__GetAvailablePhysicalMemory(
    _In_ struct VBoot* bootInformation)
{
    struct VBootMemoryEntry* entries;
    size_t                   memorySize = 0;
    TRACE("__GetAvailablePhysicalMemory(entries=%u)", bootInformation->Memory.NumberOfEntries);

    entries = (struct VBootMemoryEntry*)bootInformation->Memory.Entries;
    for (unsigned int i = 0; i < bootInformation->Memory.NumberOfEntries; i++) {
        TRACE("__GetAvailablePhysicalMemory found area PhysicalBase=0x%llx, Length=0x%llx",
              entries[i].PhysicalBase, entries[i].Length);
        if (entries[i].Type == VBootMemoryType_Available) {
            memorySize += entries[i].Length;
        }
    }

    TRACE("__GetAvailablePhysicalMemory available memory=0x%" PRIxIN, memorySize);
    return memorySize;
}

static oserr_t
__AddKernelMapping(
    _In_ paddr_t physicalBase,
    _In_ vaddr_t virtualBase,
    _In_ size_t  length)
{
    PlatformMemoryMapping_t* mapping;
    TRACE("__AddKernelMapping(i=%i, physical=0x%" PRIxIN ", virtual=0x%" PRIxIN ", length=0x%" PRIxIN ")",
          g_kernelMappingIndex, physicalBase, virtualBase, length);

    if (g_kernelMappingIndex == g_kernelMappingCapacity - 1) {
        ERROR("__AddKernelMapping maximum number of kernel mappings reached");
        return OS_EOOM;
    }

    mapping = &g_kernelMappings[g_kernelMappingIndex++];
    mapping->PhysicalBase = physicalBase;
    mapping->VirtualBase  = virtualBase;
    mapping->Length       = length;
    return OS_EOK;
}

static oserr_t
__InitializeKernelMappings(
    _In_ struct MemoryBootContext*      bootContext,
    _In_ PlatformMemoryConfiguration_t* memoryConfiguration)
{
    oserr_t osStatus;
    TRACE("__InitializeKernelMappings()");

    osStatus = __AllocateIdentity(
        bootContext,
        memoryConfiguration->PageSize * KERNEL_MAPPING_PAGECOUNT,
        (void**)&g_kernelMappings
    );
    if (osStatus != OS_EOK) {
        return osStatus;
    }

    memset(g_kernelMappings, 0, memoryConfiguration->PageSize * KERNEL_MAPPING_PAGECOUNT);

    // calculate the max number of kernel mappings we support
    g_kernelMappingCapacity = (int)(
            (memoryConfiguration->PageSize * KERNEL_MAPPING_PAGECOUNT) 
                / sizeof(PlatformMemoryMapping_t));
    
    // keep a null entry
    g_kernelMappingCapacity--;
    TRACE("__InitializeKernelMappings g_kernelMappingCapacity=%i", g_kernelMappingCapacity);
    return OS_EOK;
}

/**
 * @brief Tell whether a physical range shares any byte with the device pool.
 */
static bool
__OverlapsDevicePool(
    _In_ const struct MemoryBootContext* bootContext,
    _In_ uint64_t                        base,
    _In_ uint64_t                        length)
{
    uint64_t poolBase = bootContext->DevicePoolBase;

    if (bootContext->DevicePoolLength == 0 || length == 0) {
        return false;
    }
    return base < poolBase + bootContext->DevicePoolLength && poolBase < base + length;
}

/**
 * @brief Fetch the architecture's selected device pool before handing RAM to
 *        page allocators.
 *
 * On ARM64, the early boot mapper already picked this range and mapped it
 * uncached, so generic memory setup asks ArchMmuGetDevicePool instead of picking
 * a different region on its own.
 */
static void
__FindDevicePool(
    _In_ struct MemoryBootContext* bootContext)
{
    PlatformDevicePool_t pool;
    oserr_t              status;

    // ArchMmuGetDevicePool logs the failure reason itself.
    status = ArchMmuGetDevicePool(&pool);
    if (status != OS_EOK) {
        bootContext->DevicePoolLength = 0;
        return;
    }

    bootContext->DevicePoolBase = pool.Base;
    bootContext->DevicePoolLength = pool.Length;
    bootContext->DevicePoolCached = pool.Cached;
}

/**
 * @brief Cuts the part below FirstAllocatableAddress off an Available entry.
 *
 * @param bootContext The boot context, which holds the address.
 * @param entry       The Available entry.
 * @param baseOut     Receives the first address that may be used.
 * @param lengthOut   Receives the length from there to the end of the entry.
 * @return true when part of the entry may be used, false when the whole entry
 *         lies below the address.
 */
static bool
__AllocatablePart(
    _In_  const struct MemoryBootContext* bootContext,
    _In_  const struct VBootMemoryEntry*  entry,
    _Out_ uint64_t*                       baseOut,
    _Out_ uint64_t*                       lengthOut)
{
    uint64_t skipped;

    if (entry->PhysicalBase >= bootContext->FirstAllocatableAddress) {
        *baseOut = entry->PhysicalBase;
        *lengthOut = entry->Length;
        return entry->Length != 0;
    }

    skipped = bootContext->FirstAllocatableAddress - entry->PhysicalBase;
    if (skipped >= entry->Length) {
        return false;
    }
    *baseOut = bootContext->FirstAllocatableAddress;
    *lengthOut = entry->Length - skipped;
    return true;
}

// Size each mask's free-range array for its worst possible fragmentation.
static oserr_t
__SizeAllocatorStorage(
    _In_ struct MemoryBootContext*            bootContext,
    _In_ const struct VBoot*                  boot,
    _In_ const PlatformMemoryConfiguration_t* configuration)
{
    const struct VBootMemoryEntry* entries = (const void*)(uintptr_t)boot->Memory.Entries;
    uint64_t first;
    uint64_t last;
    uint64_t low;
    size_t   pages;
    size_t   bytes;
    size_t   size;
    size_t   pageSize = configuration->PageSize;

    for (int mask = 0; mask < configuration->MemoryMaskCount; mask++) {
        low = mask == 0 ? 0 : (uint64_t)configuration->MemoryMasks[mask - 1] + 1;
        size = 0;
        
        for (unsigned int i = 0; i < boot->Memory.NumberOfEntries; i++) {
            if (entries[i].Type != VBootMemoryType_Available || entries[i].Length == 0) {
                continue;
            }
            
            first = entries[i].PhysicalBase;
            if (entries[i].Length - 1 > UINT64_MAX - first) {
                return OS_EINVALPARAMS;
            }
            
            last = first + entries[i].Length - 1;
            if (first < low) {
                first = low;
            }
            if (last > configuration->MemoryMasks[mask]) {
                last = configuration->MemoryMasks[mask];
            }
            if (first > last) {
                continue;
            }
            
            pages = (size_t)((last - first) / pageSize + 1);
            bytes = MemoryStackCalculateSize(pages);
            if (bytes == 0 || bytes > SIZE_MAX - size) {
                return OS_EOOM;
            }
            size += bytes;
        }

        // Even an empty mask has a valid empty stack. Round its mapping and
        // boot allocation identically so later relocation covers all storage.
        if (size == 0) {
            size = pageSize;
        }
        if (size > SIZE_MAX - (pageSize - 1)) {
            return OS_EOOM;
        }
        bootContext->AllocatorStorageSize[mask] = DIVUP(size, pageSize) * pageSize;
    }
    return OS_EOK;
}

static oserr_t
__InitializeIdentityMemory(
    _In_ struct MemoryBootContext*      bootContext,
    _In_ struct VBoot*                  bootInformation,
    _In_ PlatformMemoryConfiguration_t* memoryConfiguration)
{
    struct VBootMemoryEntry* entries;
    size_t                   sizeRequired;
    size_t                   extraSize;
    size_t                   pageSize = memoryConfiguration->PageSize;
    TRACE("__InitializeIdentityMemory()");

    // All allocator metadata is reserved here; runtime stack operations never
    // allocate recursively while holding a physical memory allocator lock.
    sizeRequired = 0;
    for (int i = 0; i < memoryConfiguration->MemoryMaskCount; i++) {
        if (bootContext->AllocatorStorageSize[i] > SIZE_MAX - sizeRequired) {
            return OS_EOOM;
        }
        sizeRequired += bootContext->AllocatorStorageSize[i];
    }
    if (pageSize > (SIZE_MAX - sizeRequired) / KERNEL_MAPPING_PAGECOUNT) {
        return OS_EOOM;
    }
    
    sizeRequired += pageSize * KERNEL_MAPPING_PAGECOUNT;
    extraSize = StaticMemoryPoolCalculateSize(
        memoryConfiguration->MemoryMap.Shared.Length,
        pageSize
    );
    if (extraSize > SIZE_MAX - sizeRequired) {
        return OS_EOOM;
    }
    sizeRequired += extraSize;

    // The GA tree storage is rounded to pages by __AllocateIdentity too.
    if (sizeRequired > SIZE_MAX - (pageSize - 1)) {
        return OS_EOOM;
    }

    sizeRequired = DIVUP(sizeRequired, pageSize) * pageSize;
    TRACE("__InitializeIdentityMemory sizeRequired=0x%" PRIxIN, sizeRequired);
    
    entries = (struct VBootMemoryEntry*)bootInformation->Memory.Entries;
    for (unsigned int i = 0; i < bootInformation->Memory.NumberOfEntries; i++) {
        struct VBootMemoryEntry* entry = &entries[i];
        uint64_t                 base;
        uint64_t                 length;

        if (entry->Type != VBootMemoryType_Available || !__AllocatablePart(bootContext, entry, &base, &length)) {
            continue;
        }

        // Boot memory must not land in the device pool, whose pages may be
        // mapped uncached and must never be used for anything else.
        if (!__OverlapsDevicePool(bootContext, base, sizeRequired) && length >= sizeRequired) {
            TRACE("__InitializeIdentityMemory found area PhysicalBase=0x%llx, Length=0x%llx",
                  (unsigned long long)base, (unsigned long long)length);
            bootContext->BootMemoryStart   = (uintptr_t)base;
            bootContext->BootMemoryAddress = (uintptr_t)base;
            bootContext->BootMemoryEnabled = 1;
            return OS_EOK;
        }
    }

    ERROR("__InitializeIdentityMemory no free RAM entry holds 0x%" PRIxIN " bytes of boot memory "
          "outside the device pool", sizeRequired);
    return OS_EOOM;
}

static oserr_t
__DisableIdentityMemory(
    _In_ struct MemoryBootContext* bootContext,
    _In_ StaticMemoryPool_t*       globalAccessMemory)
{
    oserr_t osStatus;
    int        i;

    TRACE("__DisableIdentityMemory()");
    bootContext->BootMemoryEnabled = 0;

    // Add the kernel mappings that have been created with identity mappings
    // 1. Physical Memory Managers
    for (i = 0; i < MEMORY_MASK_COUNT; i++) {
        if (bootContext->IdentityMappings[i].Length == 0) {
            continue;
        }

        // Allocate virtual memory for the identity mapping
        bootContext->IdentityMappings[i].VirtualBase = StaticMemoryPoolAllocate(
            globalAccessMemory,
            bootContext->IdentityMappings[i].Length
        );
        
        // Add the kernel mapping for the identity mapping
        osStatus = __AddKernelMapping(
            bootContext->IdentityMappings[i].PhysicalBase,
            bootContext->IdentityMappings[i].VirtualBase,
            bootContext->IdentityMappings[i].Length
        );
        if (osStatus != OS_EOK) {
            return osStatus;
        }
    }

    // 2. GA Memory range (map it into itself)
    bootContext->IdentityMappings[MEMORY_MASK_COUNT].VirtualBase = StaticMemoryPoolAllocate(
        globalAccessMemory,
        bootContext->IdentityMappings[MEMORY_MASK_COUNT].Length
    );
    osStatus = __AddKernelMapping(
        bootContext->IdentityMappings[MEMORY_MASK_COUNT].PhysicalBase,
        bootContext->IdentityMappings[MEMORY_MASK_COUNT].VirtualBase,
        bootContext->IdentityMappings[MEMORY_MASK_COUNT].Length
    );
    return osStatus;
}

oserr_t
__AllocateIdentity(
    _In_  struct MemoryBootContext* bootContext,
    _In_  size_t                    size,
    _Out_ void**                    memory)
{
    TRACE("__AllocateIdentity(size=0x%" PRIxIN ")", size);
    if (!bootContext || !bootContext->BootMemoryEnabled) {
        return OS_ENOTSUPPORTED;
    }

    // all allocations will be page aligned for good reasons
    // especially since allocations for page tables and whatnot are
    // made through here.
    if (size % GetMachine()->MemoryGranularity) {
        size += GetMachine()->MemoryGranularity;
        size -= (size % GetMachine()->MemoryGranularity);
    }

    *memory = (void*)bootContext->BootMemoryAddress;
    bootContext->BootMemoryAddress += size;
    return OS_EOK;
}

oserr_t
MachineAllocateBootMemory(
    _In_  size_t   memoryMask,
    _In_  size_t   size,
    _Out_ vaddr_t* virtualBaseOut,
    _Out_ paddr_t* physicalBaseOut)
{
    SystemMemoryAllocator_t* allocator = &GetMachine()->PhysicalMemory.Allocator;
    MemoryStack_t*           stack = NULL;
    uintptr_t                physicalBase;
    vaddr_t                  virtualBase = 0;
    size_t                   pageCount;
    oserr_t                  status = OS_EOOM;

    if (physicalBaseOut == NULL || size == 0 ||
        size > SIZE_MAX - (GetMachine()->MemoryGranularity - 1)) {
        return OS_EINVALPARAMS;
    }

    pageCount = DIVUP(size, GetMachine()->MemoryGranularity);
    if (pageCount > INT_MAX) {
        return OS_ENOTSUPPORTED;
    }

    // Early callers describe the result as one physical extent. Searching for
    // that extent must finish before mapping it or changing accounting.
    for (int i = allocator->MaskCount - 1; i >= 0; i--) {
        if (memoryMask != 0 && memoryMask < allocator->Masks[i]) {
            continue;
        }

        stack = &allocator->Region[i].Stack;
        status = MemoryStackPopContiguous(stack, size, 0, 0, &physicalBase);
        if (status != OS_EOOM) {
            break;
        }
    }
    if (status != OS_EOK) {
        return status;
    }

    if (virtualBaseOut != NULL) {
        virtualBase = StaticMemoryPoolAllocate(&GetMachine()->GlobalAccessMemory, size);
        if (virtualBase == 0) {
            status = OS_EOOM;
            goto error;
        }
        status = __AddKernelMapping(physicalBase, virtualBase, size);
        if (status != OS_EOK) {
            StaticMemoryPoolFree(&GetMachine()->GlobalAccessMemory, virtualBase);
            goto error;
        }
        *virtualBaseOut = virtualBase;
    }

    GetMachine()->NumberOfFreeMemoryBlocks -= pageCount;
    *physicalBaseOut = physicalBase;

    return OS_EOK;

error:
    (void)MemoryStackPush(stack, physicalBase, (int)pageCount);
    return status;
}

static oserr_t
__InitializePhysicalMemory(
    _In_ struct MemoryBootContext*      bootContext,
    _In_ SystemMemoryAllocator_t*       physicalMemory,
    _In_ PlatformMemoryConfiguration_t* memoryConfiguration)
{
    TRACE("__InitializePhysicalMemory()");

    physicalMemory->MaskCount = memoryConfiguration->MemoryMaskCount;
    for (int i = 0; i < memoryConfiguration->MemoryMaskCount; i++) {
        physicalMemory->Masks[i] = memoryConfiguration->MemoryMasks[i];
    }

    for (int i = 0; i < memoryConfiguration->MemoryMaskCount; i++) {
        oserr_t   oserr;
        uintptr_t memory;
        
        oserr = __AllocateIdentity(
            bootContext,
            bootContext->AllocatorStorageSize[i],
            (void**)&memory
        );
        if (oserr != OS_EOK) {
            return oserr;
        }

        // update the address in the boot context
        bootContext->IdentityMappings[i].PhysicalBase = memory;
        bootContext->IdentityMappings[i].Length       = bootContext->AllocatorStorageSize[i];

        SpinlockConstruct(&physicalMemory->Region[i].Lock);
        oserr = MemoryStackConstruct(
            &physicalMemory->Region[i].Stack,
            memoryConfiguration->PageSize,
            memory,
            bootContext->AllocatorStorageSize[i]
        );
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}

static oserr_t
__FillRange(
    _In_ SystemMemoryAllocator_t* physicalMemory,
    _In_ uintptr_t                baseAddress,
    _In_ size_t                   length,
    _In_ size_t                   pageSize)
{
    size_t  sizeAvailable;
    size_t  blockCount;
    oserr_t status;

    for (int j = 0; j < physicalMemory->MaskCount && length; j++) {
        if (baseAddress > physicalMemory->Masks[j]) {
            continue;
        }

        // Compare inclusive distances so an unrestricted mask does not wrap
        // when the range begins at physical zero.
        sizeAvailable = length;
        if (length - 1 > physicalMemory->Masks[j] - baseAddress) {
            sizeAvailable = physicalMemory->Masks[j] - baseAddress + 1;
        }
        
        blockCount = sizeAvailable / pageSize;
        if (blockCount > INT_MAX) {
            return OS_ENOTSUPPORTED;
        }
        
        status = MemoryStackPush(
            &physicalMemory->Region[j].Stack,
            baseAddress,
            (int)blockCount
        );
        if (status != OS_EOK) {
            return status;
        }

        // add statistics so we can keep track of free memory
        GetMachine()->NumberOfFreeMemoryBlocks += (size_t)blockCount;

        // adjust base and length
        baseAddress += sizeAvailable;
        length      -= sizeAvailable;
    }
    return length == 0 ? OS_EOK : OS_EOOM;
}

// Make sure we filter out pages that are allocated to the device pool
static oserr_t
__FillAroundDevicePool(
    _In_ struct MemoryBootContext* bootContext,
    _In_ SystemMemoryAllocator_t*  physicalMemory,
    _In_ uintptr_t                 baseAddress,
    _In_ size_t                    length,
    _In_ size_t                    pageSize)
{
    oserr_t   status;
    uintptr_t poolBase = (uintptr_t)bootContext->DevicePoolBase;
    uintptr_t poolEnd  = poolBase + bootContext->DevicePoolLength;

    // If the range does not overlap with the device pool, fill it entirely.
    if (!__OverlapsDevicePool(bootContext, baseAddress, length)) {
        return __FillRange(physicalMemory, baseAddress, length, pageSize);
    }
    
    // Fill pages before the device pool
    if (baseAddress < poolBase) {
        status = __FillRange(physicalMemory, baseAddress, poolBase - baseAddress, pageSize);
        if (status != OS_EOK) {
            return status;
        }
    }
    
    // Fill pages after the device pool
    if (baseAddress + length > poolEnd) {
        return __FillRange(physicalMemory, poolEnd, (baseAddress + length) - poolEnd, pageSize);
    }
    return OS_EOK;
}

static oserr_t
__FillPhysicalMemory(
    _In_ struct MemoryBootContext* bootContext,
    _In_ struct VBoot*             bootInformation,
    _In_ SystemMemoryAllocator_t*  physicalMemory,
    _In_ size_t                    pageSize)
{
    unsigned int             i;
    size_t                   reservedMemorySize;
    oserr_t                  status;
    struct VBootMemoryEntry* entries;
    TRACE("__FillPhysicalMemory()");

    // Calculate the used boot memory
    reservedMemorySize = bootContext->BootMemoryAddress - bootContext->BootMemoryStart;

    entries = (struct VBootMemoryEntry*)bootInformation->Memory.Entries;
    for (i = 0; i < bootInformation->Memory.NumberOfEntries; i++) {
        struct VBootMemoryEntry* entry = &entries[i];
        uint64_t                 allocatableBase;
        uint64_t                 allocatableLength;

        if (entry->Type == VBootMemoryType_Available &&
            __AllocatablePart(bootContext, entry, &allocatableBase, &allocatableLength)) {
            uintptr_t baseAddress = (uintptr_t)allocatableBase;
            size_t    length      = (size_t)allocatableLength;

            // adjust values if we allocated this segment for boot memory
            if (baseAddress == bootContext->BootMemoryStart) {
                baseAddress += reservedMemorySize;
                length      -= reservedMemorySize;
            }

            TRACE("__FillPhysicalMemory region %i: 0x%" PRIxIN " => 0x%" PRIxIN,
                  i, baseAddress, baseAddress + length);
            status = __FillAroundDevicePool(
                bootContext,
                physicalMemory,
                baseAddress,
                length,
                pageSize
            );
            if (status != OS_EOK) {
                return status;
            }
        }
    }
    return OS_EOK;
}

static oserr_t
__InitializeGlobalAccessMemory(
    _In_ struct MemoryBootContext* bootContext,
    _In_ StaticMemoryPool_t*       globalAccessMemory,
    _In_ SystemMemoryMap_t*        memoryMap,
    _In_ size_t                    pageSize)
{
    size_t  gaMemorySize;
    void*   gaMemory;
    oserr_t osStatus;
    TRACE("__InitializeGlobalAccessMemory()");

    gaMemorySize = StaticMemoryPoolCalculateSize(
        memoryMap->Shared.Length,
        pageSize
    );

    osStatus = __AllocateIdentity(bootContext, gaMemorySize, &gaMemory);
    if (osStatus != OS_EOK) {
        return OS_EOOM;
    }

    // Update the boot context with the new physical mapping
    bootContext->IdentityMappings[MEMORY_MASK_COUNT].PhysicalBase = (paddr_t)gaMemory;
    bootContext->IdentityMappings[MEMORY_MASK_COUNT].Length       = gaMemorySize;

    TRACE("__InitializeGlobalAccessMemory initial size of ga memory to 0x%" PRIxIN, memoryMap->Shared.Length);
    gaMemorySize = memoryMap->Shared.Length;
    if (!IsPowerOfTwo(gaMemorySize)) {
        gaMemorySize = NextPowerOfTwo(gaMemorySize) >> 1U;
        TRACE("__InitializeGlobalAccessMemory adjusting size of ga memory to 0x%" PRIxIN, gaMemorySize);
    }

    StaticMemoryPoolConstruct(
        globalAccessMemory,
        gaMemory,
        memoryMap->Shared.Start,
        gaMemorySize,
        pageSize
    );
    return OS_EOK;
}

#ifdef __OSCONFIG_HAS_MMIO
static void
__UpdateSystemAddresses(
    _In_ struct MemoryBootContext* bootContext)
{
    TRACE("__UpdateSystemAddresses()");

    // Update all addresses used by physical memory
    for (int i = 0; i < GetMachine()->PhysicalMemory.Allocator.MaskCount; i++) {
        TRACE("__UpdateSystemAddresses relocating %i to 0x%" PRIxIN,
              i, bootContext->IdentityMappings[i].VirtualBase);
        MemoryStackRelocate(
            &GetMachine()->PhysicalMemory.Allocator.Region[i].Stack,
            bootContext->IdentityMappings[i].VirtualBase
        );
    }

    // Update the data store address of GA
    TRACE("__UpdateSystemAddresses relocating GA to 0x%" PRIxIN,
          bootContext->IdentityMappings[MEMORY_MASK_COUNT].VirtualBase);
    StaticMemoryPoolRelocate(
        &GetMachine()->GlobalAccessMemory,
        (void*)bootContext->IdentityMappings[MEMORY_MASK_COUNT].VirtualBase
    );
}
#endif

static void
__InitializeBootTLS(
    _In_ SystemCpuCore_t* cpuCore)
{
    // Set the first entry of the TLS to point to the core structure,
    // when threads migrate they need this pointer updated.
    __set_reserved(0, (uintptr_t)cpuCore);

    // add any other per-core data here
}

/**
 * @brief Start handing out the device pool's pages, once the heap and system
 *        space work.
 *
 * The pool's range was kept out of the page allocator earlier. Its free-range
 * metadata is mapped directly in the kernel space instead of coming from
 * kmalloc, so pools larger than 128 MiB do not hit the slab size ceiling.
 */
static oserr_t
__InitializeDevicePool(
    _In_ struct MemoryBootContext*            bootContext,
    _In_ const PlatformMemoryConfiguration_t* configuration)
{
    size_t   pageCount = bootContext->DevicePoolLength / configuration->PageSize;
    size_t   storageSize;
    size_t   metadataPages;
    size_t   mappedSize;
    paddr_t* pages;
    vaddr_t  storageAddress = 0;
    oserr_t  oserr;
    oserr_t  cleanupStatus;

    if (bootContext->DevicePoolLength == 0) {
        return OS_EOK;
    }

    storageSize = MemoryStackCalculateSize(pageCount);
    if (storageSize == 0) {
        ERROR("__InitializeDevicePool: cannot size metadata for %" PRIuIN " pool pages", pageCount);
        return OS_EOOM;
    }

    if (storageSize > SIZE_MAX - (configuration->PageSize - 1)) {
        ERROR("__InitializeDevicePool: metadata size %" PRIuIN " overflows page alignment", storageSize);
        return OS_EOOM;
    }

    metadataPages = DIVUP(storageSize, configuration->PageSize);
    mappedSize = metadataPages * configuration->PageSize;
    if (metadataPages > SIZE_MAX / sizeof(paddr_t)) {
        ERROR("__InitializeDevicePool: page list for %" PRIuIN " metadata pages overflows", metadataPages);
        return OS_EOOM;
    }

    pages = kmalloc(metadataPages * sizeof(paddr_t));
    if (pages == NULL) {
        ERROR("__InitializeDevicePool: cannot allocate page list for %" PRIuIN " metadata pages",
              metadataPages);
        return OS_EOOM;
    }

    oserr = MemorySpaceMap(
        &GetMachine()->SystemSpace,
        &(struct MemorySpaceMapOptions) {
            .Pages = pages,
            .Length = mappedSize,
            .Mask = __MASK,
            .Flags = MAPPING_COMMIT | MAPPING_DOMAIN,
            .PlacementFlags = MAPPING_VIRTUAL_GLOBAL
        },
        &storageAddress
    );
    kfree(pages);
    if (oserr != OS_EOK) {
        ERROR("__InitializeDevicePool: cannot map %" PRIuIN " bytes of pool metadata: %u",
              mappedSize, oserr);
        return oserr;
    }

    oserr = SystemMemoryInitializeDeviceRegion(
        &GetMachine()->PhysicalMemory,
        bootContext->DevicePoolBase,
        bootContext->DevicePoolLength,
        bootContext->DevicePoolCached,
        (void*)storageAddress,
        storageSize
    );
    if (oserr != OS_EOK) {
        ERROR("__InitializeDevicePool: cannot register device pool: %u", oserr);
        cleanupStatus = MemorySpaceUnmap(&GetMachine()->SystemSpace, storageAddress, mappedSize);
        if (cleanupStatus != OS_EOK) {
            ERROR("__InitializeDevicePool: cannot unmap pool metadata after failure: %u", cleanupStatus);
        }
        return oserr;
    }

    DEBUG("Device pool 0x%llx, %" PRIuIN " bytes, %s",
          (unsigned long long)bootContext->DevicePoolBase, bootContext->DevicePoolLength,
          bootContext->DevicePoolCached ? "cached" : "uncached");
    return OS_EOK;
}

oserr_t
MachineMemoryInitialize(
    _In_ SystemMachine_t* machine,
    _In_ SystemCpuCore_t* cpuCore)
{
    struct MemoryBootContext      bootContext;
    PlatformMemoryConfiguration_t configuration;
    size_t                        memorySize;
    oserr_t                       oserr;
    TRACE("MachineMemoryInitialize()");

    if (!machine) {
        return OS_EINVALPARAMS;
    }

    // Verify the size of available memory - require atleast 64mb (configurable some day)
    memorySize = __GetAvailablePhysicalMemory(&machine->BootInformation);
    if (memorySize < (64 * BYTES_PER_MB)) {
        ERROR("MachineMemoryInitialize available system memory was below 64mb (memorySize=%" PRIuIN "B)", memorySize);
        return OS_EINVALPARAMS;
    }

    // Get fixed virtual memory layout and platform page size
    ArchMmuGetConfiguration(&configuration);

    // Some configuration values we store in the machine structure for later use
    memcpy(&machine->MemoryMap, &configuration.MemoryMap, sizeof(SystemMemoryMap_t));
    machine->MemoryGranularity    = configuration.PageSize;
    machine->NumberOfMemoryBlocks = memorySize / machine->MemoryGranularity;

    // Initialize the memory boot context that keeps some state for us while initializing
    // system memory.
    memset(&bootContext, 0, sizeof(struct MemoryBootContext));
    bootContext.FirstAllocatableAddress = configuration.FirstAllocatableAddress;

    // Decide on the device pool first, so neither boot memory nor the page
    // allocator can take its pages.
    __FindDevicePool(&bootContext);

    oserr = __SizeAllocatorStorage(&bootContext, &machine->BootInformation, &configuration);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Find a suitable area where we can allocate continous physical pages for systems
    // that require (ident-mapped) memory. This is memory where the pointers need to be valid
    // both before and after we switch to the new virtual address space.
    oserr = __InitializeIdentityMemory(
        &bootContext,
        &machine->BootInformation,
        &configuration
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Initialize the kernel mappings first. Kernel mappings are mappings we want the platform the do when
    // switching to the new virtual addressing space. This is to avoid having identity mapped memory when we are
    // done allocating for basic systems.
    oserr = __InitializeKernelMappings(&bootContext, &configuration);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // prepare the physical memory allocator
    SystemMemoryConstruct(
        &machine->PhysicalMemory,
        0,
        0,
        configuration.PageSize,
        0
    );

    // initialize the subsystems
    oserr = __InitializePhysicalMemory(
        &bootContext,
        &machine->PhysicalMemory.Allocator,
        &configuration
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Create the Global Access Memory Region which will be used to allocate kernel/system
    // virtual mappings that can be used to facilitate system services
    // It will start from the next free lower physical region and go up to
    // memoryMap->KernelRegion.Length
    oserr = __InitializeGlobalAccessMemory(
        &bootContext,
        &machine->GlobalAccessMemory,
        &machine->MemoryMap,
        machine->MemoryGranularity
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    // At this point no further boot allocations will be made, and thus we can start adding
    // the remaining free physical pages to the physical memory manager
    oserr = __DisableIdentityMemory(&bootContext, &machine->GlobalAccessMemory);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // fill the memory allocators, as we need them for allocating boot memory
    oserr = __FillPhysicalMemory(
        &bootContext,
        &machine->BootInformation,
        &machine->PhysicalMemory.Allocator,
        machine->MemoryGranularity
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Switch to the new virtual space
#ifdef __OSCONFIG_HAS_MMIO
    oserr = MemorySpaceInitialize(
        &machine->SystemSpace,
        &machine->BootInformation,
        g_kernelMappings
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    // At this point our physical memory managers and GA memory needs
    // updating. Otherwise, they won't be accessible.
    __UpdateSystemAddresses(&bootContext);

    // Invalidate memory map as it is no longer accessible
    machine->BootInformation.Memory.NumberOfEntries = 0;
    machine->BootInformation.Memory.Entries         = 0;
#endif

    // Initialize per-core memory structures
    __InitializeBootTLS(cpuCore);

    // Initialize the slab allocator now that subsystems are up
    MemoryCacheInitialize();

    oserr = __InitializeDevicePool(&bootContext, &configuration);
    if (oserr != OS_EOK) {
        return oserr;
    }

    __PrintMemoryUsage();
    return OS_EOK;
}
