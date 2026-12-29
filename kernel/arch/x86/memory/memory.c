/**
 * MollenOS
 *
 * Copyright 2018, Philip Meulengracht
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
 * Memory Utility Functions
 *   - Implements helpers and utility functions with the MemoryInitialize.
 */

#define __MODULE "MEM0"
//#define __TRACE

#include <x86/layout.h>
#include <arch/irqstate.h>
#include <arch/mmu.h>
#include <arch/x86/arch.h>
#include <assert.h>
#include <debug.h>
#include <heap.h>
#include <machine.h>
#include <os/types/shm.h>
#include <string.h>
#include <x86/cpu.h>
#include <x86/memory.h>
#include <x86/memory-map.h>

// Interface to the arch-specific
extern void memory_invalidate_addr(uintptr_t pda);
extern void memory_load_cr3(uintptr_t pda);
extern void memory_reload_cr3(void);
extern void memory_paging_init(uintptr_t pda, paddr_t stackPhysicalBase, vaddr_t stackVirtualBase);

extern uintptr_t g_kernelcr3;
extern uintptr_t g_kernelpd;

// x86 uses a cached device pool below 4 GiB, aligned to its full size.
// Placing it under 4 GiB keeps it reachable by 32-bit PCI devices, and x86
// hardware keeps DMA accesses coherent with CPU caches.
//
// On AMD64 the pool is 16 MiB, the size AArch64 uses. Each IOMMU unit takes
// a 2 MiB pool for its tables from it, so a 2 MiB device pool would be used
// up by one unit and leave nothing for SHM device buffers and bounce buffers
// (docs/iommu-patch-5b.md, D4). On i386 the pool stays at 2 MiB, so a 32-bit
// machine with little RAM does not give up more of it.
#if defined(__amd64__)
#define X86_DEVICE_POOL_SIZE 0x1000000
#else
#define X86_DEVICE_POOL_SIZE 0x200000
#endif

// Boot-CPU state. Save the first selection so repeated calls return the same pool.
static PlatformDevicePool_t g_devicePool;
static oserr_t              g_devicePoolStatus;
static bool                 g_devicePoolSelected;

// Disable the atomic wrong alignment, as they are aligned and are sanitized
// in the arch-specific layer
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Watomic-alignment"
#endif

void
ArchMmuGetConfiguration(
        _In_ PlatformMemoryConfiguration_t* configuration)
{
    configuration->PageSize = PAGE_SIZE;

    configuration->MemoryMap.Shared.Start  = MEMORY_LOCATION_SHARED_START;
    configuration->MemoryMap.Shared.Length = MEMORY_LOCATION_SHARED_END - MEMORY_LOCATION_SHARED_START;

    configuration->MemoryMap.UserCode.Start  = MEMORY_LOCATION_RING3_CODE;
    configuration->MemoryMap.UserCode.Length = MEMORY_LOCATION_RING3_CODE_END - MEMORY_LOCATION_RING3_CODE;

    configuration->MemoryMap.UserHeap.Start  = MEMORY_LOCATION_RING3_HEAP;
    configuration->MemoryMap.UserHeap.Length = MEMORY_LOCATION_RING3_HEAP_END - MEMORY_LOCATION_RING3_HEAP;

    configuration->MemoryMap.ThreadLocal.Start  = MEMORY_LOCATION_RING3_THREAD_START;
    configuration->MemoryMap.ThreadLocal.Length = MEMORY_LOCATION_RING3_THREAD_END - MEMORY_LOCATION_RING3_THREAD_START;

    // initialize masks
    // 1MB - BIOS
    // 16MB - ISA
    // 2GB - 32 bit drivers (for broken devices)
    // 4GB - 32 bit drivers
    // rest
    configuration->MemoryMaskCount = 0;
    configuration->MemoryMasks[configuration->MemoryMaskCount++] = MEMORY_MASK_BIOS;
    configuration->MemoryMasks[configuration->MemoryMaskCount++] = MEMORY_MASK_ISA;
    configuration->MemoryMasks[configuration->MemoryMaskCount++] = MEMORY_MASK_2GB;
    configuration->MemoryMasks[configuration->MemoryMaskCount++] = MEMORY_MASK_32BIT;
#if defined(__amd64__)
    configuration->MemoryMasks[configuration->MemoryMaskCount++] = MEMORY_MASK_64BIT;
#endif

    // Page 0 stays with the firmware (X86_FIRMWARE_PAGE_END).
    configuration->FirstAllocatableAddress = (paddr_t)X86_FIRMWARE_PAGE_END;
}

oserr_t
ArchMmuGetDevicePool(
    _Out_ PlatformDevicePool_t* poolOut)
{
    if (poolOut == NULL) {
        return OS_EINVALPARAMS;
    }

    if (!g_devicePoolSelected) {
        PlatformDevicePool_t pool = { .Cached = true };

        g_devicePoolStatus = SystemMemoryFitDeviceRegion(
            &GetMachine()->BootInformation,
            X86_DEVICE_POOL_SIZE,
            MEMORY_MASK_32BIT,
            X86_DEVICE_POOL_SIZE,
            &pool.Base,
            &pool.Length
        );
        if (g_devicePoolStatus == OS_EOK) {
            g_devicePool = pool;
        }
        g_devicePoolSelected = true;
    }

    if (g_devicePoolStatus != OS_EOK) {
        ERROR("ArchMmuGetDevicePool: device pool unavailable (%u), device allocations will fail: "
              "no free RAM below 4 GiB fits the pool", g_devicePoolStatus);
        return g_devicePoolStatus;
    }

    *poolOut = g_devicePool;
    return OS_EOK;
}


static uintptr_t
ConvertGenericAttributesToX86(
    _In_ unsigned int flags)
{
    uintptr_t nativeFlags = 0;

    if (flags & MAPPING_COMMIT) {
        nativeFlags |= PAGE_PRESENT;
    } else {
        nativeFlags |= PAGE_RESERVED;
    }
    if (flags & MAPPING_USERSPACE) {
        nativeFlags |= PAGE_USER;
    }
    if (flags & MAPPING_NOCACHE) {
        nativeFlags |= PAGE_CACHE_DISABLE;
    }
    if (!(flags & MAPPING_READONLY)) {
        nativeFlags |= PAGE_WRITE;
    }
    if (flags & MAPPING_ISDIRTY) {
        nativeFlags |= PAGE_DIRTY;
    }
    if (flags & MAPPING_PERSISTENT) {
        nativeFlags |= PAGE_PERSISTENT;
    }
    return nativeFlags;
}

// Takes a whole entry. The bits of the frame address are ignored.
static unsigned int
ConvertX86AttributesToGeneric(
    _In_ uintptr_t nativeFlags)
{
    unsigned int flags = 0;

    if (nativeFlags & (PAGE_PRESENT | PAGE_RESERVED)) {
        if (!(nativeFlags & PAGE_NX)) {
            flags |= MAPPING_EXECUTABLE;
        }
        if (nativeFlags & PAGE_PRESENT) {
            flags |= MAPPING_COMMIT;
        }
        if (!(nativeFlags & PAGE_WRITE)) {
            flags |= MAPPING_READONLY;
        }
        if (nativeFlags & PAGE_USER) {
            flags |= MAPPING_USERSPACE;
        }
        if (nativeFlags & PAGE_CACHE_DISABLE) {
            flags |= MAPPING_NOCACHE;
        }
        if (nativeFlags & PAGE_PERSISTENT) {
            flags |= MAPPING_PERSISTENT;
        }
        if (nativeFlags & PAGE_DIRTY) {
            flags |= MAPPING_ISDIRTY;
        }
    }
    return flags;
}

void
ArchMmuSwitchMemorySpace(
    _In_ MemorySpace_t* memorySpace)
{
    assert(memorySpace != NULL);
    assert(memorySpace->PlatformData.Cr3PhysicalAddress != 0);
    assert(memorySpace->PlatformData.Cr3VirtualAddress != 0);
    memory_load_cr3(memorySpace->PlatformData.Cr3PhysicalAddress);
}

oserr_t
ArchMmuGetPageAttributes(
        _In_  MemorySpace_t* memorySpace,
        _In_  vaddr_t        startAddress,
        _In_  int            pageCount,
        _In_  unsigned int*  attributeValues,
        _Out_ int*           pagesRetrievedOut)
{
    PAGE_MASTER_LEVEL* parentDirectory;
    PAGE_MASTER_LEVEL* directory;
    PageTable_t*       pageTable;
    int                isCurrent, update;
    uintptr_t          x86Attributes;
    int                index;
    int                pagesRetrieved = 0;
    oserr_t            osStatus       = OS_EOK;

    if (!attributeValues || !pagesRetrievedOut) {
        return OS_EINVALPARAMS;
    }

    directory = MmVirtualGetMasterTable(memorySpace, startAddress, &parentDirectory, &isCurrent);
    while (pageCount) {
        pageTable = MmVirtualGetTable(parentDirectory, directory, startAddress, isCurrent, 0, &update);
        if (update) {
            memory_reload_cr3();
        }
        
        if (pageTable == NULL) {
            osStatus = (pagesRetrieved == 0) ? OS_ENOENT : OS_EINCOMPLETE;
            break;
        }

        index = PAGE_TABLE_INDEX(startAddress);
        for (; index < ENTRIES_PER_PAGE && pageCount; index++, pageCount--, pagesRetrieved++, startAddress += PAGE_SIZE) {
            x86Attributes = atomic_load(&pageTable->Pages[index]);
            attributeValues[pagesRetrieved] = ConvertX86AttributesToGeneric(x86Attributes);
        }
    }
    *pagesRetrievedOut = pagesRetrieved;
    return osStatus;
}

oserr_t
ArchMmuUpdatePageAttributes(
        _In_  MemorySpace_t* memorySpace,
        _In_  vaddr_t        startAddress,
        _In_  int            pageCount,
        _In_  unsigned int*  attributes,
        _Out_ int*           pagesUpdatedOut)
{
    PAGE_MASTER_LEVEL* parentDirectory;
    PAGE_MASTER_LEVEL* directory;
    PageTable_t*       pageTable;
    uintptr_t          x86Attributes;
    int                isCurrent, update;
    int                index;
    int                pagesUpdated = 0;
    oserr_t         osStatus     = OS_EOK;

    if (!attributes || !pagesUpdatedOut) {
        return OS_EINVALPARAMS;
    }

    x86Attributes = ConvertGenericAttributesToX86(*attributes);
    
    // For kernel mappings we would like to mark the mappings global
    if (ISINRANGE(startAddress, MEMORY_LOCATION_SHARED_START, MEMORY_LOCATION_SHARED_END)) {
        if (CpuHasFeatures(0, CPUID_FEAT_EDX_PGE) == OS_EOK) {
            x86Attributes |= PAGE_GLOBAL;
        }
    }

    directory = MmVirtualGetMasterTable(memorySpace, startAddress, &parentDirectory, &isCurrent);
    while (pageCount) {
        pageTable = MmVirtualGetTable(parentDirectory, directory, startAddress, isCurrent, 0, &update);
        if (pageTable == NULL) {
            osStatus = (pagesUpdated == 0) ? OS_ENOENT : OS_EINCOMPLETE;
            break;
        }

        index = PAGE_TABLE_INDEX(startAddress);
        for (; index < ENTRIES_PER_PAGE && pageCount; index++, pageCount--, pagesUpdated++, startAddress += PAGE_SIZE) {
            uintptr_t mapping        = atomic_load(&pageTable->Pages[index]);
            uintptr_t updatedMapping = (mapping & PAGE_FRAME_MASK) | x86Attributes;
            if (!pagesUpdated) {
                *attributes = ConvertX86AttributesToGeneric(mapping);
            }
            
            if (!atomic_compare_exchange_strong(&pageTable->Pages[index], &mapping, updatedMapping)) {
                if (isCurrent) {
                    memory_invalidate_addr(startAddress);
                }
                osStatus = (pagesUpdated == 0) ? OS_EBUSY : OS_EINCOMPLETE;
                break;
            }
            
            if (isCurrent) {
                memory_invalidate_addr(startAddress);
            }
        }
    }
    *pagesUpdatedOut = pagesUpdated;
    return osStatus;
}

oserr_t
ArchMmuCommitVirtualPage(
        _In_  MemorySpace_t* memorySpace,
        _In_  vaddr_t        startAddress,
        _In_  const paddr_t* physicalAddresses,
        _In_  int            pageCount,
        _Out_ int*           pagesComittedOut)
{
    PAGE_MASTER_LEVEL* parentDirectory;
    PAGE_MASTER_LEVEL* directory;
    PageTable_t*       pageTable;
    int                update;
    int                isCurrent;
    int                index;
    int                pagesComitted = 0;
    oserr_t         osStatus      = OS_EOK;

    if (!physicalAddresses || !pagesComittedOut) {
        return OS_EINVALPARAMS;
    }

    directory = MmVirtualGetMasterTable(memorySpace, startAddress, &parentDirectory, &isCurrent);
    while (pageCount && osStatus == OS_EOK) {
        pageTable = MmVirtualGetTable(parentDirectory, directory, startAddress, isCurrent, 0, &update);
        if (!pageTable) {
            osStatus = (pagesComitted == 0) ? OS_ENOENT : OS_EINCOMPLETE;
            break;
        }

        index = PAGE_TABLE_INDEX(startAddress);
        for (; index < ENTRIES_PER_PAGE && pageCount > 0;
               index++, pageCount--, pagesComitted++, startAddress += PAGE_SIZE) {
            uintptr_t mapping    = atomic_load(&pageTable->Pages[index]);
            uintptr_t newMapping = (mapping & ~(uintptr_t)PAGE_RESERVED) | PAGE_PRESENT;

            // A reservation keeps its attributes when it is committed. It gets the new frame,
            // unless it already has one.
            if ((mapping & PAGE_FRAME_MASK) == 0) {
                newMapping |= physicalAddresses[pagesComitted] & PAGE_FRAME_MASK;
            }

            if (mapping & PAGE_PRESENT) { // Mapping was already comitted
                osStatus = (pagesComitted == 0) ? OS_EEXISTS : OS_EINCOMPLETE;
                break;
            }
            
            if (!(mapping & PAGE_RESERVED)) { // Mapping was not reserved
                osStatus = (pagesComitted == 0) ? OS_ENOENT : OS_EINCOMPLETE;
                break;
            }
            
            if (!atomic_compare_exchange_strong(&pageTable->Pages[index], &mapping, newMapping)) {
                WARNING("[arch_commit_virtual] address 0x%" PRIxIN ", was updated before us to 0x%" PRIxIN,
                      startAddress, mapping);
                if (isCurrent) {
                    memory_invalidate_addr(startAddress);
                }
                osStatus = (pagesComitted == 0) ? OS_EEXISTS : OS_EINCOMPLETE;
                break;
            }
            
            if (isCurrent) {
                memory_invalidate_addr(startAddress);
            }
        }
    }
    *pagesComittedOut = pagesComitted;
    return osStatus;
}

oserr_t
ArchMmuSetContiguousVirtualPages(
        _In_  MemorySpace_t* memorySpace,
        _In_  vaddr_t        startAddress,
        _In_  paddr_t        physicalStartAddress,
        _In_  int            pageCount,
        _In_  unsigned int   attributes,
        _Out_ int*           pagesUpdatedOut)
{
    PAGE_MASTER_LEVEL* parentDirectory;
    PAGE_MASTER_LEVEL* directory;
    PageTable_t*       pageTable;
    uintptr_t          x86Attributes;
    int                update;
    int                isCurrent;
    int                index;
    int                pagesUpdated = 0;
    oserr_t         status       = OS_EOK;
    uintptr_t          zero         = 0;

    if (!pagesUpdatedOut) {
        return OS_EINVALPARAMS;
    }

    x86Attributes = ConvertGenericAttributesToX86(attributes);
    
    // For kernel mappings we would like to mark the mappings global
    if (ISINRANGE(startAddress, MEMORY_LOCATION_SHARED_START, MEMORY_LOCATION_SHARED_END)) {
        if (CpuHasFeatures(0, CPUID_FEAT_EDX_PGE) == OS_EOK) {
            x86Attributes |= PAGE_GLOBAL;
        }
    }

    directory = MmVirtualGetMasterTable(memorySpace, startAddress, &parentDirectory, &isCurrent);
    while (pageCount && status == OS_EOK) {
        pageTable = MmVirtualGetTable(parentDirectory, directory, startAddress, isCurrent, 1, &update);
        if (!pageTable) {
            status = (pagesUpdated == 0) ? OS_EOOM : OS_EINCOMPLETE;
            break;
        }

        index = PAGE_TABLE_INDEX(startAddress);
        for (; index < ENTRIES_PER_PAGE && pageCount;
               index++, pageCount--, pagesUpdated++, startAddress += PAGE_SIZE, physicalStartAddress += PAGE_SIZE) {
            uintptr_t mapping = (physicalStartAddress & PAGE_FRAME_MASK) | x86Attributes;
            if (!atomic_compare_exchange_strong(&pageTable->Pages[index], &zero, mapping)) {
                // Tried to replace a value that was not 0
                WARNING("[arch_update_virtual_cont] failed to map 0x%" PRIxIN ", existing mapping was in place 0x%" PRIxIN,
                      startAddress, zero);
                if (isCurrent) {
                    memory_invalidate_addr(startAddress);
                }
                status = (pagesUpdated == 0) ? OS_EEXISTS : OS_EINCOMPLETE;
                break;
            }
            
            if (isCurrent) {
                memory_invalidate_addr(startAddress);
            }
        }
    }
    *pagesUpdatedOut = pagesUpdated;
    return status;
}

oserr_t
ArchMmuReserveVirtualPages(
        _In_  MemorySpace_t*   memorySpace,
        _In_  vaddr_t startAddress,
        _In_  int              pageCount,
        _In_  unsigned int     attributes,
        _Out_ int*             pagesReservedOut)
{
    PAGE_MASTER_LEVEL* parentDirectory;
    PAGE_MASTER_LEVEL* directory;
    PageTable_t*       pageTable;
    uintptr_t          x86Attributes;
    int                update;
    int                isCurrent;
    int                index;
    int                pagesReserved = 0;
    oserr_t            status        = OS_EOK;
    uintptr_t          zero          = 0;

    if (!pagesReservedOut) {
        return OS_EINVALPARAMS;
    }

    x86Attributes = ConvertGenericAttributesToX86(attributes);
    
    // For kernel mappings we would like to mark the mappings global
    if (ISINRANGE(startAddress, MEMORY_LOCATION_SHARED_START, MEMORY_LOCATION_SHARED_END)) {
        if (CpuHasFeatures(0, CPUID_FEAT_EDX_PGE) == OS_EOK) {
            x86Attributes |= PAGE_GLOBAL;
        }
    }

    directory = MmVirtualGetMasterTable(memorySpace, startAddress, &parentDirectory, &isCurrent);
    while (pageCount && status == OS_EOK) {
        pageTable = MmVirtualGetTable(parentDirectory, directory, startAddress, isCurrent, 1, &update);
        if (!pageTable) {
            status = (pagesReserved == 0) ? OS_EOOM : OS_EINCOMPLETE;
            break;
        }

        index = PAGE_TABLE_INDEX(startAddress);
        for (; index < ENTRIES_PER_PAGE && pageCount; index++, pageCount--, pagesReserved++, startAddress += PAGE_SIZE) {
            if (!atomic_compare_exchange_strong(&pageTable->Pages[index], &zero, x86Attributes)) {
                // Tried to replace a value that was not 0
                WARNING("[arch_reserve_virtual] failed to reserve address 0x%" PRIxIN ", existing mapping was in place 0x%" PRIxIN,
                      startAddress, zero);
                status = OS_EINCOMPLETE;
                break;
            }
        }
    }
    *pagesReservedOut = pagesReserved;
    return status;
}

oserr_t
ArchMmuSetVirtualPages(
        _In_  MemorySpace_t* memorySpace,
        _In_  vaddr_t        startAddress,
        _In_  const paddr_t* physicalAddressValues,
        _In_  int            pageCount,
        _In_  unsigned int   attributes,
        _Out_ int*           pagesUpdatedOut)
{
    PAGE_MASTER_LEVEL* parentDirectory;
    PAGE_MASTER_LEVEL* directory;
    PageTable_t*       pageTable;
    uintptr_t          x86Attributes;
    int                update;
    int                isCurrent;
    int                index;
    int                pagesUpdated = 0;
    oserr_t            status       = OS_EOK;
    uintptr_t          zero         = 0;

    if (!physicalAddressValues || !pagesUpdatedOut) {
        return OS_EINVALPARAMS;
    }

    x86Attributes = ConvertGenericAttributesToX86(attributes);
    
    // For kernel mappings we would like to mark the mappings global
    if (ISINRANGE(startAddress, MEMORY_LOCATION_SHARED_START, MEMORY_LOCATION_SHARED_END)) {
        if (CpuHasFeatures(0, CPUID_FEAT_EDX_PGE) == OS_EOK) {
            x86Attributes |= PAGE_GLOBAL;
        }
    }

    directory = MmVirtualGetMasterTable(memorySpace, startAddress, &parentDirectory, &isCurrent);
    while (pageCount && status == OS_EOK) {
        pageTable = MmVirtualGetTable(
                parentDirectory,
                directory,
                startAddress,
                isCurrent,
                1,
                &update
        );
        if (!pageTable) {
            status = (pagesUpdated == 0) ? OS_EOOM : OS_EINCOMPLETE;
            break;
        }

        index = PAGE_TABLE_INDEX(startAddress);
        for (; index < ENTRIES_PER_PAGE && pageCount; index++, pageCount--, pagesUpdated++, startAddress += PAGE_SIZE) {
            uintptr_t mapping = (physicalAddressValues[pagesUpdated] & PAGE_FRAME_MASK) | x86Attributes;
            if (!atomic_compare_exchange_strong(&pageTable->Pages[index], &zero, mapping)) {
                // Tried to replace a value that was not 0
                ERROR("[arch_update_virtual] failed to update address 0x%" PRIxIN ", existing mapping was in place 0x%" PRIxIN,
                      startAddress, zero);
                if (isCurrent) {
                    memory_invalidate_addr(startAddress);
                }
                status = OS_EINCOMPLETE;
                break;
            }
            
            if (isCurrent) {
                memory_invalidate_addr(startAddress);
            }
        }
    }
    *pagesUpdatedOut = pagesUpdated;
    return status;
}

oserr_t
ArchMmuClearVirtualPages(
        _In_  MemorySpace_t* memorySpace,
        _In_  vaddr_t        startAddress,
        _In_  int            pageCount,
        _In_  paddr_t*       freedAddresses,
        _Out_ int*           freedAddressesCountOut,
        _Out_ int*           pagesClearedOut)
{
    PAGE_MASTER_LEVEL* parentDirectory;
    PAGE_MASTER_LEVEL* directory;
    PageTable_t*       pageTable;
    uintptr_t          mapping;
    int                update;
    int                isCurrent;
    int                index;
    int                pagesCleared = 0;
    int                freedPages   = 0;
    oserr_t            status       = OS_EOK;

    if (!freedAddressesCountOut || !pagesClearedOut) {
        return OS_EINVALPARAMS;
    }

    directory = MmVirtualGetMasterTable(memorySpace, startAddress, &parentDirectory, &isCurrent);
    while (pageCount) {
        pageTable = MmVirtualGetTable(parentDirectory, directory, startAddress, isCurrent, 0, &update);
        if (pageTable == NULL) {
            status = (pagesCleared == 0) ? OS_ENOENT : OS_EINCOMPLETE;
            break;
        }

        index = PAGE_TABLE_INDEX(startAddress);
        for (; index < ENTRIES_PER_PAGE && pageCount; index++, pageCount--, pagesCleared++, startAddress += PAGE_SIZE) {
            mapping = atomic_exchange(&pageTable->Pages[index], 0);
            
            // Release memory, but don't if it is a virtual mapping, that means we 
            // should not free the physical page. We only do this if the memory
            // is marked as present, otherwise we don't
            if (mapping & PAGE_PRESENT) {
                if (freedAddresses && !(mapping & PAGE_PERSISTENT)) {
                    freedAddresses[freedPages++] = mapping & PAGE_FRAME_MASK;
                }

                if (isCurrent) {
                    memory_invalidate_addr(startAddress);
                }
            }
        }
    }
    *freedAddressesCountOut = freedPages;
    *pagesClearedOut = pagesCleared;
    return status;
}

oserr_t
ArchMmuVirtualToPhysical(
        _In_  MemorySpace_t* memorySpace,
        _In_  vaddr_t        startAddress,
        _In_  int            pageCount,
        _In_  paddr_t*       physicalAddressValues,
        _Out_ int*           pagesRetrievedOut)
{
    PAGE_MASTER_LEVEL* parentDirectory;
    PAGE_MASTER_LEVEL* directory;
    PageTable_t*       pageTable;
    uintptr_t          mapping;
    int                isCurrent, update;
    int                index;
    int                pagesRetrieved = 0;
    oserr_t            status         = OS_EOK;

    if (!physicalAddressValues || !pagesRetrievedOut) {
        return OS_EINVALPARAMS;
    }

    directory = MmVirtualGetMasterTable(memorySpace, startAddress, &parentDirectory, &isCurrent);
    while (pageCount) {
        pageTable = MmVirtualGetTable(parentDirectory, directory, startAddress, isCurrent, 0, &update);
        if (pageTable == NULL) {
            status = (pagesRetrieved == 0) ? OS_ENOENT : OS_EINCOMPLETE;
            break;
        }

        index = PAGE_TABLE_INDEX(startAddress);
        for (; index < ENTRIES_PER_PAGE && pageCount; index++, pageCount--, pagesRetrieved++, startAddress += PAGE_SIZE) {
            mapping = atomic_load(&pageTable->Pages[index]);
            physicalAddressValues[pagesRetrieved] = mapping & PAGE_FRAME_MASK;
        }
    }
    *pagesRetrievedOut = pagesRetrieved;
    return status;
}

oserr_t
X86ZeroingPageCreate(
    _In_ SystemCpuCore_t* core)
{
    ArchCpuCoreBlock_t* block = CpuCorePlatformBlock(core);

    if (block->ZeroingPage != 0) {
        return OS_EOK;
    }

    // Only the address is set aside here. MmBootPrepareKernel has made the page tables of
    // all global access memory, and every memory space shares them.
    block->ZeroingPage = StaticMemoryPoolAllocate(&GetMachine()->GlobalAccessMemory, PAGE_SIZE);
    if (block->ZeroingPage == 0) {
        ERROR("X86ZeroingPageCreate: no address is left for core %u", CpuCoreId(core));
        return OS_EOOM;
    }
    return OS_EOK;
}

// The kernel has no mapping of all RAM, so the page is mapped at an address that belongs to
// the core. Interrupts are off from the choice of the core to the end. So the thread cannot
// move to another core, and nothing else on this core can use the address in between. The
// handlers that still run then (NMI, machine check) zero no pages, and the writes cannot
// fault, as the entry is present and writable.
oserr_t
ArchMmuZeroFrame(
    _In_ paddr_t      frame,
    _In_ unsigned int flags)
{
    uintptr_t    attributes = PAGE_PRESENT | PAGE_WRITE;
    PageTable_t* pageTable;
    irqstate_t   irqState;
    vaddr_t      address;
    int          update;

    if (frame == 0 || (frame & ATTRIBUTE_MASK) != 0) {
        ERROR("ArchMmuZeroFrame: 0x%" PRIxIN " is no page that can be zeroed", frame);
        return OS_EINVALPARAMS;
    }

    // Write to RAM directly when the page will be used without the cache.
    if (flags & MAPPING_NOCACHE) {
        attributes |= PAGE_CACHE_DISABLE;
    }

    irqState = ArchIrqStateDisable();
    address = CpuCorePlatformBlock(CpuCoreCurrent())->ZeroingPage;
    if (address == 0) {
        ArchIrqStateRestore(irqState);
        ERROR("ArchMmuZeroFrame: the core has no address to map 0x%" PRIxIN " at", frame);
        return OS_ENOTSUPPORTED;
    }

    pageTable = MmVirtualGetTable(NULL, (PAGE_MASTER_LEVEL*)g_kernelpd, address, 0, 0, &update);
    if (pageTable == NULL) {
        ArchIrqStateRestore(irqState);
        ERROR("ArchMmuZeroFrame: there is no page table for 0x%" PRIxIN, address);
        return OS_ENOENT;
    }

    // The CPU does not remember that an entry was not present, so there is nothing to drop
    // before the first access. The entry is not global and is not used by another core.
    atomic_store(&pageTable->Pages[PAGE_TABLE_INDEX(address)], (frame & PAGE_FRAME_MASK) | attributes);
    memset((void*)address, 0, PAGE_SIZE);

    // The next page is mapped at the same address, so this core must forget this one.
    atomic_store(&pageTable->Pages[PAGE_TABLE_INDEX(address)], 0);
    memory_invalidate_addr(address);
    ArchIrqStateRestore(irqState);
    return OS_EOK;
}

static oserr_t
__InitializePlatformMemoryData(
        _In_ MemorySpace_t* memorySpace)
{
    memorySpace->PlatformData.TssIoMap = kmalloc(GDT_IOMAP_SIZE);
    if (!memorySpace->PlatformData.TssIoMap) {
        return OS_EOOM;
    }

    if (memorySpace->Flags & MEMORY_SPACE_APPLICATION) {
        memset(memorySpace->PlatformData.TssIoMap, 0xFF, GDT_IOMAP_SIZE);
    }
    else {
        memset(memorySpace->PlatformData.TssIoMap, 0, GDT_IOMAP_SIZE);
    }
    return OS_EOK;
}

oserr_t
ArchMmuCloneVirtualSpace(
        _In_ MemorySpace_t* parent,
        _In_ MemorySpace_t* child,
        _In_ int            inherit)
{
    oserr_t osStatus;
    paddr_t    physicalAddress;
    vaddr_t    virtualAddress;

    osStatus = MmVirtualClone(parent, inherit, &physicalAddress, &virtualAddress);
    if (osStatus != OS_EOK) {
        return osStatus;
    }
    TRACE("ArchMmuCloneVirtualSpace cr3=0x%llx (virt=0x%llx)", physicalAddress, virtualAddress);

    // Update the configuration data for the memory space
    child->PlatformData.Cr3PhysicalAddress = physicalAddress;
    child->PlatformData.Cr3VirtualAddress  = virtualAddress;

    // Install the TLS mapping immediately and have it ready for thread switch
    osStatus = MemorySpaceMap(
            child,
            &(struct MemorySpaceMapOptions) {
                .VirtualStart = MEMORY_LOCATION_TLS_START,
                .Pages = &physicalAddress,
                .Length = PAGE_SIZE,
                .Mask = __MASK,
                .Flags = MAPPING_COMMIT,
                .PlacementFlags = MAPPING_VIRTUAL_FIXED
            },
            &virtualAddress
    );
    if (osStatus != OS_EOK) {
        ArchMmuDestroyVirtualSpace(child);
        return osStatus;
    }

    // Create new resources for the happy new parent :-)
    if (!parent) {
        osStatus = __InitializePlatformMemoryData(child);
        if (osStatus != OS_EOK) {
            ArchMmuDestroyVirtualSpace(child);
            return osStatus;
        }
    }
    return OS_EOK;
}

static uintptr_t
__GetBootMappingAttributes(
        _In_ unsigned int attributes)
{
    uintptr_t converted = PAGE_PRESENT | PAGE_PERSISTENT;
    if (!(attributes & VBOOT_MEMORY_RO)) {
        converted |= PAGE_WRITE;
    }
    return converted;
}

static oserr_t
__InstallFirmwareMapping(
        _In_  MemorySpace_t* memorySpace,
        _In_  vaddr_t        virtualBase,
        _In_  paddr_t        physicalBase,
        _In_  int            pageCount,
        _In_  uintptr_t      attributes)
{
    PAGE_MASTER_LEVEL* directory;
    PageTable_t*       pageTable;
    int                index;
    int                pagesUpdated = 0;
    oserr_t         status       = OS_EOK;
    TRACE("__InstallFirmwareMapping(virtualBase=0x%" PRIxIN", physicalBase=0x%" PRIxIN ", pageCount=%i)",
          virtualBase, physicalBase, pageCount);

    if (CpuHasFeatures(0, CPUID_FEAT_EDX_PGE) == OS_EOK) {
        attributes |= PAGE_GLOBAL;
    }

    directory = (PAGE_MASTER_LEVEL*)memorySpace->PlatformData.Cr3PhysicalAddress;
    while (pageCount) {
        pageTable = MmBootGetPageTable(directory, virtualBase);
        if (!pageTable) {
            ERROR("__InstallFirmwareMapping pagetable for address 0x%" PRIxIN " was not found", virtualBase);
            status = OS_EUNKNOWN;
            break;
        }

        index = PAGE_TABLE_INDEX(virtualBase);
        for (; index < ENTRIES_PER_PAGE && pageCount; index++, pageCount--, pagesUpdated++, virtualBase += PAGE_SIZE) {
            uintptr_t mapping = ((physicalBase + (pagesUpdated * PAGE_SIZE)) & PAGE_FRAME_MASK) | attributes;
            atomic_store(&pageTable->Pages[index], mapping);
        }
    }
    return status;
}

/**
 * @brief Finds the Firmware entry that covers the physical address of a boot
 * resource.
 *
 * The entries from firmware may not be sorted, so all of them are searched. A
 * Reserved entry or a missing entry is never treated as RAM, as both can be
 * device registers.
 */
static struct VBootMemoryEntry*
__BootResourceEntry(
    _In_ struct VBoot* boot,
    _In_ uint64_t      physical)
{
    struct VBootMemoryEntry* entries = (void*)(uintptr_t)boot->Memory.Entries;

    for (unsigned int i = 0; i < boot->Memory.NumberOfEntries; i++) {
        struct VBootMemoryEntry* entry = &entries[i];
        
        if (physical < entry->PhysicalBase || physical - entry->PhysicalBase >= entry->Length) {
            continue;
        }

        if (entry->Type != VBootMemoryType_Firmware ||
            (entry->Attributes & (VBOOT_MEMORY_NO_MAP | VBOOT_MEMORY_RP))) {
            return NULL;
        }
        return entry;
    }
    return NULL;
}

/**
 * @brief Maps a boot resource that is still in use into global access memory.
 *
 * Global access memory is limited, and most Firmware RAM never needs a virtual
 * mapping. If we mapped whole Firmware entries, unused boot services RAM would
 * eat up that space, and a large entry may only hold a small resource. So the
 * resource is rounded to pages and validated first, and then only those pages
 * are mapped. The caller must still be running on the loader page tables, and
 * must pass physical addresses.
 */
static oserr_t
__MapBootResource(
    _In_  MemorySpace_t* memorySpace,
    _In_  struct VBoot*  boot,
    _In_  uint64_t       physical,
    _In_  uint64_t       length,
    _Out_ vaddr_t*       virtualOut)
{
    uint64_t base;
    uint64_t end;
    uint64_t current;
    uint64_t roundedLength;
    vaddr_t  virtualBase;
    oserr_t  status;

    // Clear the virtual out, even on errors
    *virtualOut = 0;
    
    if (!length) {
        return physical ? OS_EINVALPARAMS : OS_EOK;
    }
    
    if (physical > UINTPTR_MAX - (PAGE_SIZE - 1) ||
        length > UINTPTR_MAX - (PAGE_SIZE - 1) - physical) {
        return OS_ENOTSUPPORTED;
    }
    
    base = physical & ~(uint64_t)(PAGE_SIZE - 1);
    end = (physical + length + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    roundedLength = end - base;

    // A resource can span multiple entries. Validate every page before we
    // allocate anything, including the extra bytes at either end that page
    // rounding pulls in.
    current = base;
    while (current < end) {
        struct VBootMemoryEntry* entry = __BootResourceEntry(boot, current);
        uint64_t                 next;

        if (!entry || entry->Length > UINT64_MAX - entry->PhysicalBase) {
            return OS_EINVALPARAMS;
        }
        
        next = entry->PhysicalBase + entry->Length;
        if (next > end) {
            next = end;
        }

        if (next & (PAGE_SIZE - 1)) {
            return OS_EINVALPARAMS;
        }
        current = next;
    }

    virtualBase = StaticMemoryPoolAllocate(
        &GetMachine()->GlobalAccessMemory,
        (size_t)roundedLength
    );
    if (!virtualBase) {
        return OS_EOOM;
    }

    current = base;
    while (current < end) {
        struct VBootMemoryEntry* entry = __BootResourceEntry(boot, current);
        uint64_t                 next;
        
        next = entry->PhysicalBase + entry->Length;
        if (next > end) {
            next = end;
        }

        status = __InstallFirmwareMapping(
            memorySpace,
            virtualBase + (uintptr_t)(current - base),
            (paddr_t)current,
            (int)((next - current) / PAGE_SIZE),
            __GetBootMappingAttributes(entry->Attributes)
        );
        if (status != OS_EOK) {
            // Boot stops if this fails. The page tables may already point into
            // this virtual range, so we can't give it back to the pool.
            return status;
        }

        current = next;
    }

    *virtualOut = virtualBase + (uintptr_t)(physical - base);
    return OS_EOK;
}

static oserr_t
__MapBootResources(
    _In_  MemorySpace_t* memorySpace,
    _In_  struct VBoot*  boot,
    _Out_ uintptr_t*     stackMapping)
{
    vaddr_t virtual;
    oserr_t status;

    // The kernel image and Phoenix are mapped elsewhere. These are the only
    // physical pointers we must update before we switch away from the loader
    // page tables.
    status = __MapBootResource(memorySpace, boot, boot->Stack.Base, boot->Stack.Length, stackMapping);
    if (status != OS_EOK) {
        return status;
    }

    boot->Stack.Base = *stackMapping;

    status = __MapBootResource(
        memorySpace,
        boot,
        boot->ConfigurationTable,
        (uint64_t)boot->ConfigurationTableCount * boot->ConfigurationEntrySize,
        &virtual
    );
    if (status != OS_EOK) {
        return status;
    }

    boot->ConfigurationTable = virtual;

    status = __MapBootResource(
        memorySpace,
        boot,
        boot->Ramdisk.Data,
        boot->Ramdisk.Length,
        &virtual
    );
    if (status != OS_EOK) {
        return status;
    }

    boot->Ramdisk.Data = virtual;
    return OS_EOK;
}

static oserr_t
__CreateKernelMappings(
        _In_ MemorySpace_t*           memorySpace,
        _In_ PlatformMemoryMapping_t* kernelMappings)
{
    PlatformMemoryMapping_t* i;
    TRACE("__CreateKernelMappings()");

    i = kernelMappings;
    while (i->Length) {
        int        pageCount = (int)DIVUP(i->Length, PAGE_SIZE);
        oserr_t osStatus = __InstallFirmwareMapping(
                memorySpace,
                i->VirtualBase,
                i->PhysicalBase,
                pageCount,
                PAGE_PRESENT | PAGE_WRITE
        );
        if (osStatus != OS_EOK) {
            return osStatus;
        }

        // go to next entry, the kernel mappings end with a 0 entry
        i++;
    }
    return OS_EOK;
}

static oserr_t
__InitializeTLS(
        _In_ MemorySpace_t* memorySpace)
{
    uintptr_t  tlsPhysical;
    oserr_t osStatus;
    TRACE("__InitializeTLS()");

    osStatus = MachineAllocateBootMemory(
        0,
        PAGE_SIZE,
        NULL,
        (paddr_t*)&tlsPhysical
    );
    if (osStatus != OS_EOK) {
        return osStatus;
    }

    return __InstallFirmwareMapping(
            memorySpace,
            MEMORY_LOCATION_TLS_START,
            tlsPhysical,
            1,
            PAGE_PRESENT | PAGE_WRITE
    );
}

oserr_t
ArchMmuLoadKernel(
        _In_ MemorySpace_t*           memorySpace,
        _In_ struct VBoot*            bootInformation,
        _In_ PlatformMemoryMapping_t* kernelMappings)
{
    TRACE("ArchMmuLoadKernel()");

    uintptr_t stackVirtual = 0;
    uintptr_t stackPhysical;
    oserr_t   osStatus;

    // Create the system kernel virtual memory space, this call identity maps all
    // memory allocated by AllocateBootMemory, and also allocates some itself
    MmBootPrepareKernel();

    // Update the configuration data for the memory space
    memorySpace->PlatformData.Cr3PhysicalAddress = g_kernelcr3;
    memorySpace->PlatformData.Cr3VirtualAddress  = g_kernelpd;
    memorySpace->PlatformData.TssIoMap           = NULL;        // fill this in later when we allocate tss

    // store the physical base of the stack
    stackPhysical = (uintptr_t)bootInformation->Stack.Base;

    // Copy the memory map while the loader page tables can still reach it.
    // The shared memory setup drops the map after the switch. From then on the
    // classifier (memory-map.c) reads the copy.
    osStatus = X86MemoryMapSave(bootInformation);
    if (osStatus != OS_EOK) {
        ERROR("ArchMmuLoadKernel: saving the memory map failed: %u", osStatus);
        return osStatus;
    }

    // Install the TLS mapping for the boot thread
    osStatus = __InitializeTLS(memorySpace);
    if (osStatus != OS_EOK) {
        return osStatus;
    }

    // Map the boot resources that are still in use before we replace the
    // loader page tables. The rest of the Firmware RAM stays reserved, and
    // does not use up any global access memory.
    osStatus = __MapBootResources(memorySpace, bootInformation, &stackVirtual);
    if (osStatus != OS_EOK) {
        return osStatus;
    }

    // Ensure that the stack mapping was found
    if (stackVirtual == 0) {
        ERROR("ArchMmuLoadKernel: Stack mapping not found");
        return OS_ENOENT;
    }

    // Pages can be zeroed as soon as the kernel runs on its own page tables
    osStatus = X86ZeroingPageCreate(GetMachine()->Processor.Cores);
    if (osStatus != OS_EOK) {
        return osStatus;
    }

    // Create all the kernel mappings
    osStatus = __CreateKernelMappings(memorySpace, kernelMappings);
    if (osStatus != OS_EOK) {
        return osStatus;
    }

    // initialize paging and swap the stack address to virtual one, so we don't crap out.
    TRACE("ArchMmuLoadKernel: g_kernelcr3=0x%" PRIxIN ", stackPhysical=0x%" PRIxIN ", stackVirtual=0x%" PRIxIN,
          g_kernelcr3, stackPhysical, stackVirtual);
    memory_paging_init(g_kernelcr3, stackPhysical, stackVirtual);

    // The kernel has left the page tables of the loader. None of its own pages with code is a
    // page of a program.
    CpuSmepInitialize();

    return OS_EOK;
}

// An x86 CPU sees writes to memory that holds instructions, also when they are
// made through another mapping or by another CPU. There is nothing to do.
void
ArchMmuSyncCode(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    _CRT_UNUSED(memorySpace);
    _CRT_UNUSED(address);
    _CRT_UNUSED(length);
}

void
ArchMmuInvalidateTlb(
    _In_Opt_ void*  Start,
    _In_Opt_ size_t Length)
{
    if (Start == NULL) {
        // TODO: disable PGE bit
        memory_reload_cr3();
    } else {
        uintptr_t Offset       = ((uintptr_t)Start) & ATTRIBUTE_MASK;
        size_t    AdjustLength = Offset + Length;
        uintptr_t StartAddress = ((uintptr_t)Start) & PAGE_MASK;
        uintptr_t EndAddress   = ((StartAddress + AdjustLength) & PAGE_MASK) + PAGE_SIZE;
        for (; StartAddress < EndAddress; StartAddress += PAGE_SIZE) {
            memory_invalidate_addr(StartAddress);
        }
    }
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
