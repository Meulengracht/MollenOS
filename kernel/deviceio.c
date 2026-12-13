/**
 * Copyright 2017, Philip Meulengracht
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
 */
#define __MODULE        "DVIO"
//#define __TRACE

#include <arch/utils.h>
#include <arch/io.h>
#include <arch/mmu.h>
#include <assert.h>
#include <debug.h>
#include <deviceio.h>
#include <ds/list.h>
#include <handles/handle.h>
#include <heap.h>
#include <limits.h>
#include <memoryspace.h>
#include <threading.h>
#include <string.h>

#define VOID_KEY(Key) (void*)(uintptr_t)Key

/**
 * Where a registry entry is. An entry is in g_ioSpaces from its registration
 * until it is removed. DestroySystemDeviceIo removes it at once, so the same
 * range can be registered again right after. The handle of the entry is
 * cleaned up later by the handle janitor, which then only frees a removed
 * entry.
 */
enum DeviceIoEntryState {
    DeviceIoEntryRegistered,
    DeviceIoEntryRemoved
};

typedef struct DeviceIOEntry {
    element_t               Header;
    DeviceIo_t              Io;
    uuid_t                  Owner;
    uintptr_t               MappedAddress;
    enum DeviceIoEntryState State;
} DeviceIOEntry_t;

static list_t g_ioSpaces = LIST_INIT;

struct VerifyContext {
    DeviceIo_t* IoSpace;
    int         Valid;
};

// Two ranges overlap when each one starts at or before the last unit of the
// other. This also covers a new range that holds a registered one inside it.
static int
__RangesOverlap(
    _In_ size_t firstStart,
    _In_ size_t firstLimit,
    _In_ size_t secondStart,
    _In_ size_t secondLimit)
{
    return firstStart <= secondLimit && secondStart <= firstLimit;
}

// The name of the thread that registers, for the overlap warning. Before
// threads exist the kernel itself registers.
static const char*
__RegisteringThreadName(void)
{
    const char* name = ThreadName(ThreadCurrentForCore(ArchGetProcessorCoreId()));

    return name != NULL ? name : "kernel";
}

static int
__DetectIoOverlaps(
    _In_ int        index,
    _In_ element_t* element,
    _In_ void*      context)
{
    DeviceIOEntry_t*      pIoEntry      = element->value;
    struct VerifyContext* verifyContext = context;

    if (verifyContext->IoSpace->Type != pIoEntry->Io.Type) {
        return LIST_ENUMERATE_CONTINUE;
    }

    if (pIoEntry->Io.Type == DeviceIoPortBased) {
        size_t systemIoStart = pIoEntry->Io.Access.Port.Base;
        size_t systemIoLimit = pIoEntry->Io.Access.Port.Base + pIoEntry->Io.Access.Port.Length - 1;
        size_t verifyIoLimit = verifyContext->IoSpace->Access.Port.Base + verifyContext->IoSpace->Access.Port.Length - 1;

        verifyContext->Valid = !__RangesOverlap(
                verifyContext->IoSpace->Access.Port.Base, verifyIoLimit, systemIoStart, systemIoLimit);

        if (!verifyContext->Valid) {
            WARNING("__DetectIoOverlaps found overlap in io space 0x%" PRIxIN
                            " => 0x%" PRIxIN " [overlap: 0x%" PRIxIN " => 0x%" PRIxIN "], io-space %u, for thread %s",
                    verifyContext->IoSpace->Access.Port.Base, verifyIoLimit,
                    systemIoStart, systemIoLimit, pIoEntry->Io.Id, __RegisteringThreadName());
        }
    }
    else if (pIoEntry->Io.Type == DeviceIoMemoryBased) {
        size_t systemIoStart = pIoEntry->Io.Access.Memory.PhysicalBase;
        size_t systemIoLimit = pIoEntry->Io.Access.Memory.PhysicalBase + pIoEntry->Io.Access.Memory.Length - 1;
        size_t verifyIoLimit = verifyContext->IoSpace->Access.Memory.PhysicalBase + verifyContext->IoSpace->Access.Memory.Length - 1;

        verifyContext->Valid = !__RangesOverlap(
                verifyContext->IoSpace->Access.Memory.PhysicalBase, verifyIoLimit, systemIoStart, systemIoLimit);

        if (!verifyContext->Valid) {
            WARNING("__DetectIoOverlaps found overlap in memory space 0x%" PRIxIN
                    " => 0x%" PRIxIN " [overlap: 0x%" PRIxIN " => 0x%" PRIxIN "], io-space %u, for thread %s",
                    verifyContext->IoSpace->Access.Memory.PhysicalBase, verifyIoLimit,
                    systemIoStart, systemIoLimit, pIoEntry->Io.Id, __RegisteringThreadName());
        }
    }

    if (!verifyContext->Valid) {
        WARNING("__DetectIoOverlaps found overlap in device io space");
        return LIST_ENUMERATE_STOP;
    }
    return LIST_ENUMERATE_CONTINUE;
}

// Handle destructor of a registration made by RegisterSystemDeviceIo. The
// handle layer calls it with the resource given to CreateHandle, which is the
// registry entry and not the caller's DeviceIo_t. The handle janitor runs it
// some time after the handle was destroyed. An entry that
// DestroySystemDeviceIo already took out of the registry is only freed here.
// Any other entry, for example one of a process that ended without destroying
// it, is removed here, which frees its range.
static void
__DestroySystemDeviceIo(
    _In_ void* resource)
{
    DeviceIOEntry_t* ioEntry = resource;

    TRACE("__DestroySystemDeviceIo(id=%u)", ioEntry->Io.Id);

    if (ioEntry->State == DeviceIoEntryRemoved) {
        kfree(ioEntry);
        return;
    }

    // A range that is still mapped stays registered. Removing it would let a
    // new registration map the same registers while this mapping exists. The
    // handle is gone, so the range stays taken until the system restarts.
    if (ioEntry->Owner != UUID_INVALID) {
        WARNING("__DestroySystemDeviceIo: io-space %u is still acquired by %u, keeping its registration",
                ioEntry->Io.Id, ioEntry->Owner);
        return;
    }

    list_remove(&g_ioSpaces, &ioEntry->Header);
    kfree(ioEntry);
}

static const char*
__ClassName(
    _In_ enum FirmwareMemoryClass memoryClass)
{
    switch (memoryClass) {
        case FirmwareMemoryClassDevice:      return "device registers";
        case FirmwareMemoryClassFirmwareRam: return "firmware RAM";
        case FirmwareMemoryClassKernelRam:   return "kernel RAM";
    }
    return "unknown";
}

/**
 * @brief Logs why RegisterSystemDeviceIo refused a memory range.
 *
 * Writes one warning with the range, the thread and memory space that asked,
 * and the answer of ArchFirmwareClassifyMemory. When a memory map entry
 * decided the answer, its type (enum VBootMemoryType) and attribute bits
 * (VBOOT_MEMORY_*) are printed too. The driver that loses its registers only
 * sees the error code, so this line is the only place that says why.
 *
 * @param physical       First byte of the range the caller asked for.
 * @param length         Length the caller asked for.
 * @param status         Result of ArchFirmwareClassifyMemory.
 * @param classification Its answer. Only the entry fields are valid when
 *                       status is not OS_EOK.
 */
static void
__WarnRefusedMemory(
    _In_ uintptr_t                                  physical,
    _In_ size_t                                     length,
    _In_ oserr_t                                    status,
    _In_ const struct FirmwareMemoryClassification* classification)
{
    Thread_t*   thread = ThreadCurrentForCore(ArchGetProcessorCoreId());
    const char* answer = status == OS_EOK ? __ClassName(classification->Class) : "refused";

    if (classification->Listing == FirmwareMemoryVisibilityMemoryMap) {
        WARNING("RegisterSystemDeviceIo: refused 0x%llx (0x%llx bytes) for thread %s (%u) of memory space %u, "
                "the range is %s (%u), memory map entry at 0x%llx type %u attributes 0x%llx",
                (unsigned long long)physical, (unsigned long long)length, ThreadName(thread),
                ThreadHandle(thread), GetCurrentMemorySpaceHandle(), answer, status,
                classification->EntryAddress, classification->EntryType, classification->EntryAttributes);
        return;
    }
    WARNING("RegisterSystemDeviceIo: refused 0x%llx (0x%llx bytes) for thread %s (%u) of memory space %u, "
            "the range is %s (%u), not in the memory map",
            (unsigned long long)physical, (unsigned long long)length, ThreadName(thread),
            ThreadHandle(thread), GetCurrentMemorySpaceHandle(), answer, status);
}

/**
 * @brief Checks that a memory range holds only device registers.
 *
 * AcquireSystemDeviceIo and MapSystemDeviceIo map a registered range as
 * Device memory into the caller. A range of RAM would give the caller memory
 * of the kernel, and on AArch64 the same RAM would then have two memory
 * types. So the whole pages of the range are given to
 * ArchFirmwareClassifyMemory, and the range is only accepted when the answer
 * is FirmwareMemoryClassDevice. Each refusal logs one warning.
 *
 * @param ioSpace A memory range, copied from the caller.
 * @return OS_EOK for device registers. OS_EINVALPARAMS for an empty range
 *         or one that wraps around the end of the address space.
 *         OS_EPERMISSIONS when the range holds anything else.
 */
static oserr_t
__CheckDeviceMemory(
    _In_ const DeviceIo_t* ioSpace)
{
    struct FirmwareMemoryClassification classification = { 0 };
    uintptr_t                           physical = ioSpace->Access.Memory.PhysicalBase;
    size_t                              length = ioSpace->Access.Memory.Length;
    size_t                              pageSize = GetMemorySpacePageSize();
    size_t                              offset = physical % pageSize;
    size_t                              mappedLength;
    oserr_t                             status;

    // Check the range before it is rounded out to whole pages. It must hold
    // at least one byte and must not wrap around the end of the address
    // space, and its length in whole pages must fit a size_t. A range whose
    // last byte fits also has room for the rest of its last page.
    if (length == 0 || length - 1 > UINTPTR_MAX - physical ||
        length > SIZE_MAX - offset - (pageSize - 1)) {
        WARNING("RegisterSystemDeviceIo: invalid memory range 0x%llx (0x%llx bytes)",
                (unsigned long long)physical, (unsigned long long)length);
        return OS_EINVALPARAMS;
    }
    mappedLength = (length + offset + pageSize - 1) & ~(pageSize - 1);

    status = ArchFirmwareClassifyMemory(physical - offset, mappedLength, &classification);
    if (status == OS_EOK && classification.Class == FirmwareMemoryClassDevice) {
        return OS_EOK;
    }
    __WarnRefusedMemory(physical, length, status, &classification);
    return OS_EPERMISSIONS;
}

oserr_t
RegisterSystemDeviceIo(
    _In_ DeviceIo_t* ioSpace)
{
    DeviceIOEntry_t*     ioEntry;
    DeviceIo_t           request;
    struct VerifyContext context = { .IoSpace = &request, .Valid = 1 };
    oserr_t              status;
    TRACE("RegisterSystemDeviceIo(ioSpace=0x%" PRIxIN ")", ioSpace);

    if (!ioSpace) {
        return OS_EINVALPARAMS;
    }

    // Work on one copy, so the range that is checked is the range that is
    // registered, even if the caller changes its description meanwhile.
    memcpy(&request, ioSpace, sizeof(DeviceIo_t));
    if (request.Type == DeviceIoMemoryBased) {
        status = __CheckDeviceMemory(&request);
        if (status != OS_EOK) {
            return status;
        }
    }

    // Before doing anything, we should do a over-lap
    // check before trying to register this
    list_enumerate(&g_ioSpaces, __DetectIoOverlaps, &context);
    if (!context.Valid) {
        return OS_EBUSY;
    }

    // Allocate a new system only copy of the io-space
    // as we don't want anyone to edit our copy
    ioEntry = (DeviceIOEntry_t*)kmalloc(sizeof(DeviceIOEntry_t));
    if (!ioEntry) {
        return OS_EOOM;
    }
    
    memset(ioEntry, 0, sizeof(DeviceIOEntry_t));
    ioEntry->Owner = UUID_INVALID;
    request.Id     = CreateHandle(HandleTypeGeneric, NULL, __DestroySystemDeviceIo, ioEntry);
    ioSpace->Id    = request.Id;

    // Without a handle the registration could never be destroyed, and its
    // range would stay taken.
    if (request.Id == UUID_INVALID) {
        ERROR("RegisterSystemDeviceIo: failed to create a handle for the io-space");
        kfree(ioEntry);
        return OS_EOOM;
    }
    ELEMENT_INIT(&ioEntry->Header, VOID_KEY(request.Id), ioEntry);
    memcpy(&ioEntry->Io, &request, sizeof(DeviceIo_t));
    ioEntry->State = DeviceIoEntryRegistered;

    return list_append(&g_ioSpaces, &ioEntry->Header);
}

oserr_t
DestroySystemDeviceIo(
    _In_ uuid_t id)
{
    DeviceIOEntry_t* ioEntry;
    void*            resource;
    oserr_t          status;

    TRACE("DestroySystemDeviceIo(id=%u)", id);

    // The caller must hold the handle of the registration. Its resource is
    // the registry entry, which is only trusted if it is still listed.
    resource = LookupHandle(id, HandleTypeGeneric);
    if (resource == NULL) {
        WARNING("DestroySystemDeviceIo: io-space %u is not a handle of the caller", id);
        return OS_ENOENT;
    }
    ioEntry = list_find_value(&g_ioSpaces, VOID_KEY(id));

    // Take the entry out of the registry before the handle is destroyed, so
    // the range is free when this call returns. The handle janitor runs the
    // destructor later, and that would refuse a new registration of the same
    // range until then. A range that is still acquired stays registered, and
    // the destructor logs it.
    if (ioEntry != NULL && ioEntry == resource && ioEntry->Owner == UUID_INVALID) {
        list_remove(&g_ioSpaces, &ioEntry->Header);
        ioEntry->State = DeviceIoEntryRemoved;
    }

    // OS_EINCOMPLETE means another reference keeps the handle. The entry is
    // then freed when the last reference goes.
    status = DestroyHandle(id);
    if (status != OS_EOK && status != OS_EINCOMPLETE) {
        ERROR("DestroySystemDeviceIo: destroying the handle of io-space %u failed: %u", id, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
AcquireSystemDeviceIo(
    _In_ DeviceIo_t* devIO)
{
    DeviceIOEntry_t* ioEntry;
    MemorySpace_t*   memorySpace = GetCurrentMemorySpace();
    uuid_t           coreId = ArchGetProcessorCoreId();

    if (devIO == NULL) {
        return OS_EINVALPARAMS;
    }

    TRACE("AcquireSystemDeviceIo(Id %" PRIuIN ")", devIO->Id);

    // Lookup the system copy to validate this requested operation
    ioEntry = (DeviceIOEntry_t*)list_find_value(&g_ioSpaces, VOID_KEY(devIO->Id));

    // Sanitize the system copy
    if (ioEntry == NULL || ioEntry->Owner != UUID_INVALID) {
        ERROR(" > failed to find the requested io-space, id %" PRIuIN "", devIO->Id);
        return OS_EUNKNOWN;
    }
    ioEntry->Owner = GetCurrentMemorySpaceHandle();

    switch (ioEntry->Io.Type) {
        case DeviceIoMemoryBased: {
            vaddr_t mappedAddress;
            paddr_t physicalBase = ioEntry->Io.Access.Memory.PhysicalBase;
            size_t  pageSize    = GetMemorySpacePageSize();
            size_t  length      = ioEntry->Io.Access.Memory.Length + (physicalBase % pageSize);
            oserr_t oserr       = MemorySpaceMap(
                    GetCurrentMemorySpace(),
                    &(struct MemorySpaceMapOptions) {
                        .PhysicalStart = physicalBase - (physicalBase % pageSize),
                        .Length = length,
                        .Flags = MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_NOCACHE |
                                 MAPPING_DEVICE | MAPPING_PERSISTENT,
                        .PlacementFlags = MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_PROCESS
                    },
                    &mappedAddress
            );
            if (oserr != OS_EOK) {
                ERROR(" > Failed to allocate memory for device io memory");
                ioEntry->Owner = UUID_INVALID;
                return oserr;
            }

            // Adjust for offset and store in io copies
            mappedAddress                       += physicalBase % pageSize;
            devIO->Access.Memory.VirtualBase   = mappedAddress;
            ioEntry->MappedAddress              = mappedAddress;
            return OS_EOK;
        } break;

        case DeviceIoPortBased: {
            for (size_t i = 0; i < ioEntry->Io.Access.Port.Length; i++) {
                SetDirectIoAccess(coreId, memorySpace, ((uint16_t)(ioEntry->Io.Access.Port.Base + i)), 1);
            }
            return OS_EOK;
        } break;

        default:
            ERROR(" > unimplemented device-io type %" PRIuIN "", ioEntry->Io.Type);
            break;
    }
    ioEntry->Owner = UUID_INVALID;
    return OS_EUNKNOWN;
}

oserr_t
ReleaseSystemDeviceIo(
    _In_ DeviceIo_t* devIO)
{
    DeviceIOEntry_t* ioEntry;
    MemorySpace_t*   memorySpace = GetCurrentMemorySpace();
    uuid_t           coreId = ArchGetProcessorCoreId();
    
    assert(devIO != NULL);
    TRACE("ReleaseSystemDeviceIo(Id %" PRIuIN ")", devIO->Id);

    ioEntry = (DeviceIOEntry_t*)list_find_value(&g_ioSpaces, VOID_KEY(devIO->Id));

    // Sanitize the system copy and do some security checks
    if (ioEntry == NULL || ioEntry->Owner != GetCurrentMemorySpaceHandle()) {
        ERROR(" > failed to find the requested io-space, id %" PRIuIN "", devIO->Id);
        return OS_EUNKNOWN;
    }

    switch (ioEntry->Io.Type) {
        case DeviceIoMemoryBased: {
            size_t  offset = ioEntry->Io.Access.Memory.PhysicalBase % GetMemorySpacePageSize();
            oserr_t oserr;

            // AcquireSystemDeviceIo mapped from the start of the page and
            // stored the address of the first register, which can sit inside
            // that page (the Raspberry Pi mailbox is at offset 0x880). Unmap
            // from the page start, with the offset counted once in the length.
            assert(memorySpace->GroupGlobalHandleID != UUID_INVALID);
            oserr = MemorySpaceUnmap(
                memorySpace,
                ioEntry->MappedAddress - offset,
                ioEntry->Io.Access.Memory.Length + offset
            );
            if (oserr != OS_EOK) {
                ERROR("ReleaseSystemDeviceIo: unmapping io-space %" PRIuIN " at 0x%" PRIxIN " failed: %u",
                      devIO->Id, ioEntry->MappedAddress, oserr);
            }
        } break;

        case DeviceIoPortBased: {
            for (size_t i = 0; i < ioEntry->Io.Access.Port.Length; i++) {
                SetDirectIoAccess(coreId, memorySpace, ((uint16_t)(ioEntry->Io.Access.Port.Base + i)), 0);
            }
        } break;

        default:
            ERROR(" > unimplemented device-io type %" PRIuIN "", ioEntry->Io.Type);
            break;
    }
    devIO->Access.Memory.VirtualBase      = 0;
    ioEntry->MappedAddress                 = 0;
    ioEntry->Owner                         = UUID_INVALID;
    return OS_EOK;
}

oserr_t
MapSystemDeviceIo(
    _In_  uuid_t     id,
    _In_  size_t     offset,
    _In_  size_t     length,
    _Out_ uintptr_t* mappingOut)
{
    DeviceIOEntry_t* entry;
    uintptr_t        physical;
    size_t           pageOffset;
    size_t           pageSize = GetMemorySpacePageSize();
    size_t           mapLength;
    vaddr_t          mapping;
    oserr_t          status;

    entry = list_find_value(&g_ioSpaces, VOID_KEY(id));
    if (entry == NULL) {
        return OS_ENOENT;
    }

    if (entry->Io.Type != DeviceIoMemoryBased) {
        return OS_ENOTSUPPORTED;
    }
    
    if (length == 0 || offset >= entry->Io.Access.Memory.Length) {
        return OS_EINVALPARAMS;
    }

    if (length > entry->Io.Access.Memory.Length - offset) {
        return OS_EINVALPARAMS;
    }
    
    physical = entry->Io.Access.Memory.PhysicalBase;
    if (offset > UINTPTR_MAX - physical) {
        return OS_EOVERFLOW;
    }
    
    physical += offset;
    if (length - 1 > UINTPTR_MAX - physical) {
        return OS_EOVERFLOW;
    }
    
    pageOffset = physical % pageSize;
    if (length > SIZE_MAX - pageOffset - (pageSize - 1)) {
        return OS_EOVERFLOW;
    }
    
    mapLength = length + pageOffset;
    // The VM page walkers use a signed page count.
    if (DIVUP(mapLength, pageSize) > INT_MAX) {
        return OS_EOVERFLOW;
    }
    
    status = MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .PhysicalStart = physical - pageOffset,
            .Length = mapLength,
            .Flags = MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_NOCACHE |
                     MAPPING_DEVICE | MAPPING_PERSISTENT,
            .PlacementFlags = MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_PROCESS
        },
        &mapping
    );
    if (status == OS_EOK) {
        *mappingOut = mapping + pageOffset;
    }
    return status;
}

oserr_t
CreateKernelSystemDeviceIo(
    _In_  DeviceIo_t*  sourceIoSpace,
    _Out_ DeviceIo_t** systemIoSpace)
{
    DeviceIOEntry_t* ioEntry;
    DeviceIo_t*     copy;
    uintptr_t       mapping;
    size_t          offset;
    size_t          length;
    oserr_t         status;

    *systemIoSpace = NULL;

    ioEntry = (DeviceIOEntry_t*)list_find_value(&g_ioSpaces, VOID_KEY(sourceIoSpace->Id));
    if (!ioEntry) {
        return OS_EUNKNOWN;
    }

    // Each interrupt binding owns its descriptor and mapping. Reusing the
    // registry descriptor lets unbinding one vector invalidate another's IO.
    copy = kmalloc(sizeof(DeviceIo_t));
    if (copy == NULL) {
        return OS_EOOM;
    }

    *copy = ioEntry->Io;

    if (copy->Type == DeviceIoMemoryBased) {
        offset = copy->Access.Memory.PhysicalBase % GetMemorySpacePageSize();
        if (copy->Access.Memory.Length > SIZE_MAX - offset) {
            kfree(copy);
            return OS_EOVERFLOW;
        }

        length = copy->Access.Memory.Length + offset;
        status = MemorySpaceMap(
            GetCurrentMemorySpace(),
            &(struct MemorySpaceMapOptions) {
                .PhysicalStart = copy->Access.Memory.PhysicalBase - offset,
                .Length = length,
                .Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT,
                .PlacementFlags = MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL
            },
            &mapping
        );
        if (status != OS_EOK) {
            kfree(copy);
            return status;
        }

        copy->Access.Memory.VirtualBase = mapping + offset;
    }
    
    *systemIoSpace = copy;
    return OS_EOK;
}

oserr_t
ReleaseKernelSystemDeviceIo(
    _In_ DeviceIo_t* systemIoSpace)
{
    size_t  offset;
    oserr_t status;

    if (systemIoSpace->Type == DeviceIoMemoryBased) {
        offset = systemIoSpace->Access.Memory.PhysicalBase % GetMemorySpacePageSize();
        status = MemorySpaceUnmap(
            GetCurrentMemorySpace(),
            systemIoSpace->Access.Memory.VirtualBase - offset,
            systemIoSpace->Access.Memory.Length + offset
        );
        if (status != OS_EOK) {
            // Preserve both descriptor and mapping so the binding can retry.
            return status;
        }
    }
    kfree(systemIoSpace);
    return OS_EOK;
}

// @interrupt context
uintptr_t
ValidateDeviceIoMemoryAddress(
    _In_ uintptr_t Address)
{
    TRACE("ValidateDeviceIoMemoryAddress(address 0x%" PRIxIN ")", Address);

    // Iterate and check each io-space if the process has this mapped in
    foreach(i, &g_ioSpaces) {
        DeviceIOEntry_t* IoSpace     = (DeviceIOEntry_t*)i->value;
        uintptr_t         VirtualBase = IoSpace->MappedAddress;

        // Two things has to be true before the io-space
        // is valid, it has to belong to the right process
        // and be in range 
        if (IoSpace->Owner == GetCurrentMemorySpaceHandle() && IoSpace->Io.Type == DeviceIoMemoryBased &&
            (Address >= VirtualBase && Address < (VirtualBase + IoSpace->Io.Access.Memory.Length))) {
            return IoSpace->Io.Access.Memory.PhysicalBase + (Address - VirtualBase);
        }
    }
    return 0;
}
