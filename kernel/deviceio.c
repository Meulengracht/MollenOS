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

typedef struct DeviceIOEntry {
    element_t  Header;
    DeviceIo_t Io;
    uuid_t     Owner;
    uintptr_t  MappedAddress;
} DeviceIOEntry_t;

static list_t g_ioSpaces = LIST_INIT;

struct VerifyContext {
    DeviceIo_t* IoSpace;
    int         Valid;
};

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

        verifyContext->Valid =
                !(ISINRANGE(verifyContext->IoSpace->Access.Port.Base, systemIoStart, systemIoLimit) ||
                        ISINRANGE(verifyIoLimit, systemIoStart, systemIoLimit));

        if (!verifyContext->Valid) {
            WARNING("__DetectIoOverlaps found overlap in io space 0x%" PRIxIN
                            " => 0x%" PRIxIN " [overlap: 0x%" PRIxIN " => 0x%" PRIxIN "]",
                    verifyContext->IoSpace->Access.Port.Base, verifyIoLimit,
                    systemIoStart, systemIoLimit);
        }
    }
    else if (pIoEntry->Io.Type == DeviceIoMemoryBased) {
        size_t systemIoStart = pIoEntry->Io.Access.Memory.PhysicalBase;
        size_t systemIoLimit = pIoEntry->Io.Access.Memory.PhysicalBase + pIoEntry->Io.Access.Memory.Length - 1;
        size_t verifyIoLimit = verifyContext->IoSpace->Access.Memory.PhysicalBase + verifyContext->IoSpace->Access.Memory.Length - 1;

        verifyContext->Valid =
                !(ISINRANGE(verifyContext->IoSpace->Access.Memory.PhysicalBase, systemIoStart, systemIoLimit) ||
                  ISINRANGE(verifyIoLimit, systemIoStart, systemIoLimit));

        if (!verifyContext->Valid) {
            WARNING("__DetectIoOverlaps found overlap in memory space 0x%" PRIxIN
                    " => 0x%" PRIxIN " [overlap: 0x%" PRIxIN " => 0x%" PRIxIN "]",
                    verifyContext->IoSpace->Access.Memory.PhysicalBase, verifyIoLimit,
                    systemIoStart, systemIoLimit);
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
// registry entry and not the caller's DeviceIo_t. Removing the entry frees its
// range, so the same registers can be registered again, for example when
// deviced retries the start of a PCI host.
static void
__DestroySystemDeviceIo(
    _In_ void* resource)
{
    DeviceIOEntry_t* ioEntry = resource;

    TRACE("__DestroySystemDeviceIo(id=%u)", ioEntry->Io.Id);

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

oserr_t
RegisterSystemDeviceIo(
    _In_ DeviceIo_t* ioSpace)
{
    DeviceIOEntry_t*     ioEntry;
    struct VerifyContext context = { .IoSpace = ioSpace, .Valid = 1 };
    TRACE("RegisterSystemDeviceIo(ioSpace=0x%" PRIxIN ")", ioSpace);

    if (!ioSpace) {
        return OS_EINVALPARAMS;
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
    ioSpace->Id     = CreateHandle(HandleTypeGeneric, NULL, __DestroySystemDeviceIo, ioEntry);

    // Without a handle the registration could never be destroyed, and its
    // range would stay taken.
    if (ioSpace->Id == UUID_INVALID) {
        ERROR("RegisterSystemDeviceIo: failed to create a handle for the io-space");
        kfree(ioEntry);
        return OS_EOOM;
    }
    ELEMENT_INIT(&ioEntry->Header, VOID_KEY(ioSpace->Id), ioEntry);
    memcpy(&ioEntry->Io, ioSpace, sizeof(DeviceIo_t));
    
    return list_append(&g_ioSpaces, &ioEntry->Header);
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
