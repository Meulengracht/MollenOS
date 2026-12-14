/* MollenOS
 *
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
 *
 *
 * System call implementations (Synchronization)
 *
 */
#define __MODULE "SCIF"
//#define __TRACE

#include <internal/_utils.h>
#include <async_queue.h>
#include <debug.h>
#include <futex.h>
#include <handles/handle.h>
#include <memoryspace.h>
#include <userevent.h>

oserr_t
ScFutexWait(
    _In_ OSAsyncContext_t*    asyncContext,
    _In_ OSFutexParameters_t* parameters)
{
    OSTimestamp_t  deadlineCopy;
    OSTimestamp_t* deadline = parameters->Deadline;
    oserr_t        status;

    // The deadline is an absolute time on the monotonic clock in user memory.
    // It is read once, here, and a synchronous wait gets the kernel copy.
    // A wait that can fork (asyncContext != NULL) keeps the user pointer. The
    // forked thread goes on with a copy of this kernel stack at another
    // address, so a pointer to deadlineCopy would point into the stack of the
    // thread that has returned. The caller keeps its deadline until the call
    // completes. The copy below still checks that the deadline can be read.
    if (deadline != NULL) {
        status = MemorySpaceCopyFromUser(&deadlineCopy, deadline, sizeof(OSTimestamp_t));
        if (status != OS_EOK) {
            return status;
        }
        if (asyncContext == NULL) {
            deadline = &deadlineCopy;
        }
    }

    // An asynchronous wait without a wake operation can use a wait record
    // instead of a forked thread. A record has no timer. The scheduler ends it
    // with AsyncQueueCancel when the deadline passes. FutexWaitAsync returns
    // OS_ENOTSUPPORTED when it cannot, and the forked thread is used instead.
    if (asyncContext != NULL && !(parameters->Flags & FUTEX_FLAG_OP)) {
        status = FutexWaitAsync(
                asyncContext,
                parameters->Futex0,
                parameters->Expected0,
                parameters->Flags & FUTEX_FLAG_PRIVATE
        );
        if (status != OS_ENOTSUPPORTED) {
            return status;
        }
    }

    return FutexWait(
            asyncContext,
            parameters->Futex0,
            parameters->Expected0,
            parameters->Flags,
            parameters->Futex1,
            parameters->Count,
            parameters->Op,
            deadline
    );
}

oserr_t
ScFutexWake(
    _In_ OSFutexParameters_t* parameters)
{
    // Also two versions of wake
    if (parameters->Flags & FUTEX_FLAG_OP) {
        return FutexWakeOperation(
                parameters->Futex0,
                parameters->Expected0,
                parameters->Futex1,
                parameters->Count,
                parameters->Op,
                parameters->Flags);
    }
    return FutexWake(
            parameters->Futex0,
            parameters->Expected0,
            parameters->Flags
    );
}

oserr_t ScEventCreate(
    _In_  unsigned int initialValue,
    _In_  unsigned int flags,
    _Out_ uuid_t*      handleOut,
    _Out_ atomic_int** syncAddressOut)
{
    return UserEventCreate(initialValue, flags, handleOut, syncAddressOut);
}

oserr_t
ScAsyncQueueCreate(
    _In_  uuid_t  bufferHandle,
    _Out_ uuid_t* handleOut)
{
    uuid_t  handle;
    oserr_t status;

    if (handleOut == NULL) {
        return OS_EINVALPARAMS;
    }

    status = AsyncQueueCreate(bufferHandle, &handle);
    if (status != OS_EOK) {
        return status;
    }

    status = MemorySpaceCopyToUser(handleOut, &handle, sizeof(uuid_t));
    if (status != OS_EOK) {
        // The caller never got the handle, so nothing else can be using it.
        ERROR("ScAsyncQueueCreate: failed to return queue %u: %u", handle, status);
        (void)DestroyHandle(handle);
    }
    return status;
}

oserr_t
ScAsyncQueueWait(
    _In_ uuid_t         handle,
    _In_ int            expectedSequence,
    _In_ OSTimestamp_t* deadline)
{
    OSTimestamp_t deadlineCopy;
    oserr_t       status;

    if (deadline == NULL) {
        return AsyncQueueWait(handle, expectedSequence, NULL);
    }

    status = MemorySpaceCopyFromUser(&deadlineCopy, deadline, sizeof(OSTimestamp_t));
    if (status != OS_EOK) {
        return status;
    }
    return AsyncQueueWait(handle, expectedSequence, &deadlineCopy);
}

oserr_t
ScAsyncQueueCancel(
    _In_ uuid_t            handle,
    _In_ OSAsyncContext_t* asyncContext)
{
    // The context address is only compared with the cookies of queued
    // records. It is never read.
    return AsyncQueueCancel(handle, (uint64_t)(uintptr_t)asyncContext);
}
