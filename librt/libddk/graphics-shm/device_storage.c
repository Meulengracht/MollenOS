/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Storage that a device's DMA context creates (DMACreateStorage). The kernel
 * takes the CPU cache policy from the context: a device that does not see
 * the CPU cache, such as the V3D of the Raspberry Pi, gets uncached storage,
 * a coherent device gets ordinary cached storage. Everything after the
 * creation is the same as for plain SHM storage (storage.c).
 *
 * This is a file of its own, so a program that links the SHM storage library
 * but never creates device storage does not need the DMA calls of the DDK.
 */
#include "private.h"
#include <ddk/dma/dma.h>
#include <stdlib.h>

oserr_t
GraphicsShmDeviceStorageCreate(
    _In_  struct DMAContext* context,
    _In_  uint64_t           size,
    _Out_ void**             storageOut)
{
    struct GraphicsShmBuffer* buffer;
    oserr_t                   status;

    status = GraphicsShmBufferAllocate(size, &buffer);
    if (status != OS_EOK) {
        return status;
    }
    // The storage is created for the whole capacity, so a client view token
    // can cover every page. DMACreateStorage zeroes all of it and maps it into
    // this process, with the cache policy of the device, before it returns.
    status = DMACreateStorage(context, buffer->Capacity, &buffer->Handle);
    if (status != OS_EOK) {
        free(buffer);
        return status;
    }
    *storageOut = buffer;
    return OS_EOK;
}
