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
 * Kernel mapping lookups and IPC/asynchronous ring helpers for SHM buffers.
 */

//#define __TRACE

#include <debug.h>
#include <ds/streambuffer.h>
#include <futex.h>
#include <handles/global.h>
#include <handles/handle.h>
#include <limits.h>
#include <shm/shm.h>

#include "private.h"

void
SHMIPCInitialize(
    _In_ struct SHMBuffer* buffer,
    _In_ size_t            size)
{
    // SHMCreate publishes the endpoint name after setup completes.
    // Initialize the stream first so another service can send immediately.
    streambuffer_construct(
        (streambuffer_t*)buffer->KernelMapping,
        size - sizeof(streambuffer_t),
        STREAMBUFFER_GLOBAL | STREAMBUFFER_MULTIPLE_WRITERS
    );
    TRACE("SHMIPCInitialize: id %u stream initialized with capacity %zu",
          buffer->ID, size - sizeof(streambuffer_t));
}

// Wakes the senders that wait for room in an IPC ring that goes away. Only wait
// records can still be there, as a sender that sleeps in the kernel holds a
// reference on the buffer. The jobs send again and find the receiver gone.
//
// The futex is found by the physical address of the ring, so this must run
// before the ring is unmapped. A record that stays behind would take a wake that
// is meant for the next user of the page. The wake does not depend on the
// sleeper bit of the wait word, because the receiver can write the ring and
// clear that bit.
void
SHMIPCWakeSenders(
    _In_ struct SHMBuffer* buffer)
{
    streambuffer_t* stream = (streambuffer_t*)buffer->KernelMapping;
    oserr_t         oserr;

    oserr = FutexWake(&stream->producer_wait_word, INT_MAX, 0);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        ERROR("SHMIPCWakeSenders: wake for buffer id %u failed: %u", buffer->ID, oserr);
    }
}

oserr_t
SHMKernelMapping(
    _In_  uuid_t handle,
    _Out_ void** bufferOut)
{
    struct SHMBuffer* shmBuffer;

    if (!bufferOut) {
        return OS_EINVALPARAMS;
    }

    if (LookupHandle(handle, HandleTypeSHMView) != NULL) {
        return OS_ENOTSUPPORTED;
    }

    shmBuffer = LookupHandle(handle, HandleTypeSHM);
    if (!shmBuffer) {
        return OS_ENOENT;
    }

    *bufferOut = (void*)shmBuffer->KernelMapping;
    return OS_EOK;
}

static oserr_t
__GetIPCBufferMapping(
    _In_  struct SHMBuffer* shmBuffer,
    _Out_ void**            bufferOut)
{
    if (SHM_KIND(shmBuffer->Flags) != SHM_IPC || shmBuffer->KernelMapping == 0) {
        // Both callers supply a global reference. Rejecting the buffer ends it.
        ReleaseGlobalHandleChecked(shmBuffer->ID, __func__);
        return OS_EINVALPARAMS;
    }

    *bufferOut = (void*)shmBuffer->KernelMapping;
    return OS_EOK;
}

oserr_t
SHMAcquireIPCBufferReference(
    _In_  uuid_t handleID,
    _Out_ void** bufferOut)
{
    struct SHMBuffer* shmBuffer;
    oserr_t           oserr;

    if (bufferOut == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = AcquireHandleReference(handleID, HandleTypeSHM, (void**)&shmBuffer);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return __GetIPCBufferMapping(shmBuffer, bufferOut);
}

oserr_t
SHMAcquireAsyncBufferReference(
    _In_  uuid_t  handleID,
    _Out_ void**  bufferOut,
    _Out_ size_t* lengthOut)
{
    struct SHMBuffer* shmBuffer;
    oserr_t           oserr;

    if (bufferOut == NULL || lengthOut == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = AcquireHandleReference(handleID, HandleTypeSHM, (void**)&shmBuffer);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Only an SHM_ASYNC buffer is accepted. It has a kernel mapping like an IPC
    // buffer, but it can never be the destination of an IPC message.
    if (SHM_KIND(shmBuffer->Flags) != SHM_ASYNC || shmBuffer->KernelMapping == 0) {
        ReleaseGlobalHandleChecked(shmBuffer->ID, __func__);
        return OS_EINVALPARAMS;
    }

    *bufferOut = (void*)shmBuffer->KernelMapping;
    *lengthOut = shmBuffer->Length;
    return OS_EOK;
}

oserr_t
SHMAcquireGlobalIPCBuffer(
    _In_  uuid_t globalHandleID,
    _Out_ void** bufferOut)
{
    struct SHMBuffer* shmBuffer;
    oserr_t           oserr;

    if (bufferOut == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = AcquireGlobalHandle(globalHandleID, HandleTypeSHM, (void**)&shmBuffer);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return __GetIPCBufferMapping(shmBuffer, bufferOut);
}
