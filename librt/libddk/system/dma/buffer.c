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
 * DMA buffers. Memory that DMAAllocate gets for the device and that stays
 * shared between the driver and the device until DMAFree. Also storage from
 * DMACreateStorage, ordinary SHM with the CPU cache policy of the device.
 */

#include <ddk/utils.h>
#include <os/handle.h>
#include <os/shm.h>
#include <internal/_shm.h>
#include <os/types/syscall.h>
#include <stdlib.h>

#include "private.h"

struct DMABuffer {
    struct __DMAResource Resource;
    SHMHandle_t          Storage;
};

_Static_assert(offsetof(struct DMABuffer, Resource) == 0, "Resource release frees the buffer");

oserr_t
DMAAllocate(
    _In_    struct DMAContext*            context,
    _In_    const struct DMARequirements* requirements,
    _InOut_ struct DMABuffer**            bufferOut)
{
    struct OSDmaAllocationResult result = { 0 };
    struct DMABuffer*            buffer;
    oserr_t                      status;

    if (context == NULL || requirements == NULL || bufferOut == NULL) {
        return OS_EINVALPARAMS;
    }

    if (*bufferOut != NULL || context->State != DMAContextStateOpen) {
        return OS_EBUSY;
    }

    // Allocate the local buffer object before entering the kernel. The SHM
    // attachment is embedded directly, as only this file uses it. A driver
    // that shares the memory gets its ID through DMABufferStorageId. Wrapping
    // the attachment in an OSHandle would cost another heap allocation and
    // registry entry.
    buffer = calloc(1, sizeof(struct DMABuffer));
    if (buffer == NULL) {
        return OS_EOOM;
    }

    status = Syscall_DmaAllocate(context->Handle, requirements, &result);
    if (status != OS_EOK) {
        WARNING("DMAAllocate: device %u, %zu bytes failed (%u)", context->Device, requirements->Length, status);
        free(buffer);
        return status;
    }

    buffer->Storage = result.Buffer;
    buffer->Resource.Storage = &buffer->Storage;

    status = __DMAPrepareResource(&buffer->Resource, context, &result.Mapping);
    if (status != OS_EOK) {
        return status;
    }

    TRACE("DMAAllocate: device %u, %zu bytes, %u segments",
        context->Device, buffer->Storage.Length, buffer->Resource.SegmentCount);
    *bufferOut = buffer;
    return OS_EOK;
}

oserr_t
DMACreateStorage(
    _In_  struct DMAContext* context,
    _In_  size_t             size,
    _Out_ OSHandle_t*        handleOut)
{
    SHMHandle_t* storage;
    oserr_t      status;
    oserr_t      cleanupStatus;

    if (context == NULL || handleOut == NULL || size == 0) {
        return OS_EINVALPARAMS;
    }

    if (context->State != DMAContextStateOpen) {
        return OS_EBUSY;
    }

    // The attachment is allocated before entering the kernel, so a failure
    // here never leaves storage behind in the kernel.
    storage = calloc(1, sizeof(SHMHandle_t));
    if (storage == NULL) {
        return OS_EOOM;
    }

    status = Syscall_DmaCreateStorage(context->Handle, size, storage);
    if (status != OS_EOK) {
        WARNING("DMACreateStorage: device %u, %zu bytes failed (%u)", context->Device, size, status);
        free(storage);
        return status;
    }

    // From here the handle owns the attachment. SHMRelease detaches it, which
    // frees the storage once no other process holds it.
    status = OSHandleWrap(storage->ID, OSHANDLE_SHM, storage, true, handleOut);
    if (status != OS_EOK) {
        ERROR("DMACreateStorage: OSHandleWrap device %u, buffer %u failed (%u)",
              context->Device, storage->ID, status);
        cleanupStatus = Syscall_SHMDetach(storage);
        if (cleanupStatus != OS_EOK) {
            ERROR("DMACreateStorage: Syscall_SHMDetach device %u, buffer %u failed (%u)",
                  context->Device, storage->ID, cleanupStatus);
        }
        free(storage);
        return status;
    }

    TRACE("DMACreateStorage: device %u, buffer %u, %zu bytes", context->Device, handleOut->ID, size);
    return OS_EOK;
}

void*
DMABufferData(
    _In_ const struct DMABuffer* buffer)
{
    return buffer->Storage.Buffer;
}

size_t
DMABufferSize(
    _In_ const struct DMABuffer* buffer)
{
    return buffer->Storage.Length;
}

uuid_t
DMABufferStorageId(
    _In_ const struct DMABuffer* buffer)
{
    return buffer->Storage.ID;
}

const struct DMASegment*
DMABufferSegments(
    _In_  const struct DMABuffer* buffer,
    _Out_ uint32_t*               countOut)
{
    return __DMASegments(&buffer->Resource, countOut);
}

oserr_t
DMAFree(
    _InOut_ struct DMABuffer** buffer)
{
    oserr_t status;

    if (buffer == NULL || *buffer == NULL) {
        return OS_EOK;
    }

    // Hardware quiescence is the driver's responsibility. Unlike streaming
    // mappings this memory is continuously shared and has no handoff state.
    status = __DMARelease(&(*buffer)->Resource);
    if (status == OS_EOK) {
        *buffer = NULL;
    }
    return status;
}
