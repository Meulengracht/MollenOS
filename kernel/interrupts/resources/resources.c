/**
 * MollenOS
 *
 * Copyright 2011, Philip Meulengracht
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
 * Validation, kernel mapping, and release of user fast-handler resources.
 */

#undef __MODULE
#define __MODULE "INIF"
//#define __TRACE

#include <debug.h>
#include <deviceio.h>
#include <handles/global.h>
#include <interrupts/resources.h>
#include <memoryspace.h>

uuid_t
InterruptCurrentOwner(void)
{
    MSContextSecurity_t* security = MemorySpaceGetSecurityContext();

    // Use the process ID from the security context. Threads have separate local
    // address spaces, and another thread in the same process may need to update
    // the interrupt or bus handler.
    return security != NULL ? security->GlobalHandleID : UUID_INVALID;
}

// Release the kernel I/O descriptions and mappings created for a callback.
static oserr_t
__InterruptCleanupIoResources(
    _In_    uuid_t                    id,
    _InOut_ InterruptResourceTable_t* resources)
{
    oserr_t status;

    TRACE("InterruptCleanupIoResources(id=%u)", id);
    // Clear an entry only after release succeeds. A retry then skips resources
    // already released and still knows which resource failed.
    for (int i = 0; i < INTERRUPT_MAX_IO_RESOURCES; i++) {
        if (resources->IoResources[i] != NULL) {
            status = ReleaseKernelSystemDeviceIo(resources->IoResources[i]);
            if (status != OS_EOK) {
                ERROR("InterruptCleanupIoResources: ReleaseKernelSystemDeviceIo id %u, resource %d failed: %u",
                      id, i, status);
                return status;
            }
            resources->IoResources[i] = NULL;
        }
    }
    return OS_EOK;
}

// Give the callback kernel-accessible descriptions and mappings for its I/O.
static oserr_t
__InterruptResolveIoResources(
    _In_    uuid_t                    id,
    _In_    InterruptResourceTable_t* source,
    _InOut_ InterruptResourceTable_t* destination)
{
    oserr_t status;
    oserr_t cleanupStatus;

    TRACE("InterruptResolveIoResources(id=%u)", id);
    // The callback needs kernel I/O descriptions. Record each one as it is
    // created so cleanup can find it if a later resource fails.
    for (int i = 0; i < INTERRUPT_MAX_IO_RESOURCES; i++) {
        if (source->IoResources[i] != NULL) {
            status = CreateKernelSystemDeviceIo(source->IoResources[i], &destination->IoResources[i]);
            if (status != OS_EOK) {
                ERROR("InterruptResolveIoResources: CreateKernelSystemDeviceIo id %u, resource %d failed: %u",
                      id, i, status);
                goto error;
            }
        }
    }
    
    return OS_EOK;

error:
    cleanupStatus = __InterruptCleanupIoResources(id, destination);
    if (cleanupStatus != OS_EOK) {
        ERROR("InterruptResolveIoResources: InterruptCleanupIoResources id %u failed: %u",
              id, cleanupStatus);
    }
    return status;
}

// Remove the kernel mappings recorded for the callback's memory resources.
static oserr_t
__InterruptCleanupMemoryResources(
    _In_    uuid_t                    id,
    _InOut_ InterruptResourceTable_t* resources)
{
    oserr_t status;
    size_t  length;

    TRACE("InterruptCleanupMemoryResources(id=%u)", id);
    // The recorded address can be inside a page. MemorySpaceUnmap rounds the
    // range out to whole pages, which matches the pages the clone mapped.
    for (int i = 0; i < INTERRUPT_MAX_MEMORY_RESOURCES; i++) {
        if (resources->MemoryResources[i].Address != 0) {
            length = resources->MemoryResources[i].Length;

            status = MemorySpaceUnmap(GetCurrentMemorySpace(),
                resources->MemoryResources[i].Address, length);
            if (status != OS_EOK) {
                ERROR("InterruptCleanupMemoryResources: MemorySpaceUnmap id %u, resource %d, address 0x%" PRIxIN ", length %zu failed: %u",
                      id, i, resources->MemoryResources[i].Address, length, status);
                return status;
            }
            // Clear the address only after unmapping succeeds, so a retry can
            // still find any mappings left behind.
            resources->MemoryResources[i].Address = 0;
        }
    }
    return OS_EOK;
}

// Map the callback's existing buffers at addresses it can use inside the kernel.
static oserr_t
__InterruptResolveMemoryResources(
    _In_    uuid_t                    id,
    _In_    InterruptResourceTable_t* source,
    _InOut_ InterruptResourceTable_t* destination)
{
    oserr_t      status;
    oserr_t      cleanupStatus;
    uintptr_t    updatedMapping;
    size_t       length;
    unsigned int pageFlags;
    unsigned int placementFlags;

    TRACE("InterruptResolveMemoryResources(id=%u)", id);
    // Map the existing buffers into the kernel without copying their contents.
    // The clone returns the address of the first buffer byte, even when the
    // buffer starts inside a page, so the callback sees the same offset.
    for (int i = 0; i < INTERRUPT_MAX_MEMORY_RESOURCES; i++) {
        if (source->MemoryResources[i].Address != 0) {
            length         = source->MemoryResources[i].Length;
            pageFlags      = MAPPING_COMMIT | MAPPING_PERSISTENT;
            placementFlags = MAPPING_VIRTUAL_GLOBAL | MAPPING_PHYSICAL_FIXED;
            if (source->MemoryResources[i].Flags & INTERRUPT_RESOURCE_DISABLE_CACHE) {
                pageFlags |= MAPPING_NOCACHE;
            }

            status = MemorySpaceCloneMapping(
                GetCurrentMemorySpace(),
                GetCurrentMemorySpace(),
                source->MemoryResources[i].Address,
                &updatedMapping,
                length,
                pageFlags,
                placementFlags
            );
            if (status != OS_EOK) {
                ERROR("InterruptResolveMemoryResources: MemorySpaceCloneMapping id %u, resource %d, address 0x%" PRIxIN ", length %zu failed: %u",
                      id, i, source->MemoryResources[i].Address, length, status);
                goto error;
            }
            TRACE("InterruptResolveMemoryResources: id %u, resource %d remapped from 0x%" PRIxIN " to 0x%" PRIxIN,
                  id, i, source->MemoryResources[i].Address, updatedMapping);
            destination->MemoryResources[i].Address = updatedMapping;
            destination->MemoryResources[i].Length  = source->MemoryResources[i].Length;
            destination->MemoryResources[i].Flags   = source->MemoryResources[i].Flags;
        }
    }

    return OS_EOK;

error:
    cleanupStatus = __InterruptCleanupMemoryResources(id, destination);
    if (cleanupStatus != OS_EOK) {
        ERROR("InterruptResolveMemoryResources: InterruptCleanupMemoryResources id %u failed: %u",
              id, cleanupStatus);
    }
    return status;
}

oserr_t
InterruptValidateResources(
    _In_ InterruptResourceTable_t* resources)
{
    FastInterruptMemoryResource_t* memory;

    if (resources == NULL || resources->Handler == NULL) {
        WARNING("InterruptValidateResources: missing resource table or handler");
        return OS_EINVALPARAMS;
    }
    
    for (unsigned int i = 0; i < INTERRUPT_MAX_MEMORY_RESOURCES; i++) {
        memory = &resources->MemoryResources[i];
        // A completely empty slot is optional. Partially filled slots are errors
        // because the mapper would otherwise silently skip an intended resource.
        if (memory->Address == 0 && memory->Length == 0 && memory->Flags == 0) {
            continue;
        }

        if (memory->Address == 0 || memory->Length == 0) {
            WARNING("InterruptValidateResources: resource %u has address 0x%" PRIxIN ", length %zu",
                    i, memory->Address, memory->Length);
            return OS_EINVALPARAMS;
        }

        // Check before adding length to address. An overflow could make an
        // invalid range appear valid.
        if (memory->Length > UINTPTR_MAX - memory->Address) {
            WARNING("InterruptValidateResources: resource %u address range overflows", i);
            return OS_EINVALPARAMS;
        }

        if (memory->Flags & ~INTERRUPT_RESOURCE_DISABLE_CACHE) {
            WARNING("InterruptValidateResources: resource %u has unsupported flags 0x%x", i, memory->Flags);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

oserr_t
InterruptResolveResources(
    _In_    uuid_t                    id,
    _In_    InterruptResourceTable_t* source,
    _InOut_ InterruptResourceTable_t* destination)
{
    unsigned int placementFlags;
    unsigned int pageFlags;
    oserr_t      status;
    oserr_t      cleanupStatus;
    uintptr_t    handlerMapping;
    size_t       length;

    TRACE("InterruptResolveResources(id=%u, handler=0x%" PRIxIN ")",
          id, (uintptr_t)source->Handler);

    // Validate access while the driver is current. The reference keeps the
    // event alive when interrupts arrive in another process or during cleanup.
    if (source->HandleResource != UUID_INVALID) {
        status = AcquireHandleReference(source->HandleResource, HandleTypeUserEvent, NULL);
        if (status != OS_EOK) {
            return status;
        }
        destination->HandleResource = source->HandleResource;
    }

    // Device handlers and bus handlers must fit within this code window and
    // use the supplied function table for external calls. The window is one
    // page long and starts at the entry point. The clone returns the address
    // of the entry point, with its page offset kept.
    length         = GetMemorySpacePageSize();
    pageFlags      = MAPPING_COMMIT | MAPPING_EXECUTABLE | MAPPING_READONLY;
    placementFlags = MAPPING_VIRTUAL_GLOBAL;

    status         = MemorySpaceCloneMapping(
        GetCurrentMemorySpace(),
        GetCurrentMemorySpace(),
        (vaddr_t) source->Handler,
        &handlerMapping,
        length,
        pageFlags,
        placementFlags
    );
    if (status != OS_EOK) {
        ERROR("InterruptResolveResources: MemorySpaceCloneMapping handler 0x%" PRIxIN ", length %zu failed: %u",
              (uintptr_t)source->Handler, length, status);
        goto error;
    }

    TRACE("InterruptResolveResources: handler remapped from 0x%" PRIxIN " to 0x%" PRIxIN,
          (uintptr_t)source->Handler, handlerMapping);
    // Record the code mapping before mapping data. Release uses Handler as the
    // marker that cleanup is still required, including after a later failure.
    destination->Handler = (InterruptHandler_t)handlerMapping;

    status = __InterruptResolveIoResources(id, source, destination);
    if (status != OS_EOK) {
        ERROR("InterruptResolveResources: InterruptResolveIoResources id %u failed: %u",
              id, status);
        goto error;
    }

    status = __InterruptResolveMemoryResources(id, source, destination);
    if (status != OS_EOK) {
        ERROR("InterruptResolveResources: InterruptResolveMemoryResources id %u failed: %u",
              id, status);
        goto error;
    }
    return OS_EOK;

error:
    // Cleanup can fail too. Return the original mapping error while keeping
    // any remaining mappings in destination for an explicit release retry.
    cleanupStatus = InterruptReleaseResources(id, destination);
    if (cleanupStatus != OS_EOK) {
        ERROR("InterruptResolveResources: InterruptReleaseResources id %u failed: %u",
              id, cleanupStatus);
    }
    return status;
}

void
InterruptReleaseEvent(
    _InOut_ InterruptResourceTable_t* resources)
{
    if (resources->HandleResource != UUID_INVALID) {
        ReleaseGlobalHandle(resources->HandleResource);
        resources->HandleResource = UUID_INVALID;
    }
}

// Release mappings and the event used by a device handler or bus handler.
oserr_t
InterruptReleaseResources(
    _In_    uuid_t                    id,
    _InOut_ InterruptResourceTable_t* resources)
{
    oserr_t status;
    size_t  length;

    TRACE("InterruptReleaseResources(id=%u)", id);
    // A kernel handler or a failed code mapping can leave only the event.
    if ((uintptr_t)resources->Handler == 0) {
        InterruptReleaseEvent(resources);
        return OS_EOK;
    }

    // Release data mappings first and the handler last. Keeping Handler set
    // until the end lets a failed cleanup retry the remaining resources.
    status = __InterruptCleanupIoResources(id, resources);
    if (status != OS_EOK) {
        return status;
    }

    status = __InterruptCleanupMemoryResources(id, resources);
    if (status != OS_EOK) {
        return status;
    }

    // Unmap the same one-page code window that InterruptResolveResources cloned.
    length = GetMemorySpacePageSize();

    status = MemorySpaceUnmap(GetCurrentMemorySpace(),
        (uintptr_t)resources->Handler, length);
    if (status != OS_EOK) {
        ERROR("InterruptReleaseResources: MemorySpaceUnmap handler id %u, address 0x%" PRIxIN ", length %zu failed: %u",
              id, (uintptr_t)resources->Handler, length, status);
        return status;
    }
    
    resources->Handler = NULL;
    InterruptReleaseEvent(resources);
    return OS_EOK;
}
