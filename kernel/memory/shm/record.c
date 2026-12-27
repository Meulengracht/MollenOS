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
 * Handle wrapper lifecycle for shared-memory CPU sessions, DMA contexts,
 * DMA mappings, and DMA region sessions. Serializes system calls per handle
 * and drives cancellation and cleanup on close or process exit.
 */

#include <assert.h>
#include <debug.h>
#include <handles/handle.h>
#include <heap.h>

#include "record_internal.h"

uuid_t
SHMRecordGetHandle(
    _In_ const SHMRecord_t* record)
{
    return record->Handle;
}

void*
SHMRecordDetachObject(
    _In_ SHMRecord_t* record)
{
    void* object = record->Object;
    record->Object = NULL;
    return object;
}

void
SHMRecordAttachObject(
    _In_     SHMRecord_t* record,
    _In_Opt_ void*        object)
{
    record->Object = object;
}

bool
SHMRecordHasKind(
    _In_Opt_ const SHMRecord_t* record,
    _In_     enum SHMRecordKind kind)
{
    return record != NULL && record->Ops != NULL && record->Ops->Kind == kind;
}

bool
SHMRecordIsUpdating(
    _In_ const SHMRecord_t* record)
{
    return atomic_load(&record->State) == SHMRecordUpdating;
}

void
SHMRecordPublish(
    _In_ SHMRecord_t* record)
{
    atomic_store(&record->State, SHMRecordIdle);
}

void*
SHMRecordGetObject(
    _In_ const SHMRecord_t* record)
{
    return record->Object;
}

void*
SHMRecordGetPendingOperation(
    _In_ const SHMRecord_t* record)
{
    return record->PendingOperation;
}

void
SHMRecordSetPendingOperation(
    _In_     SHMRecord_t* record,
    _In_Opt_ void*        operation)
{
    record->PendingOperation = operation;
}

static oserr_t
__ReleaseObject(
    _In_ SHMRecord_t* record,
    _In_ oserr_t    (*operation)(SHMRecord_t*))
{
    if (SHMRecordGetObject(record) == NULL) {
        return OS_EOK;
    }
    return operation(record);
}

static void
__ExitRecord(
    _In_ void* resource)
{
    SHMRecord_t* record = resource;
    oserr_t      status;

    // We end up here when the last reference is dropped, or when all threads
    // in the process group (including any background worker threads) have
    // stopped. Mark the record closed first so SHMRecordBegin refuses new
    // callers, then clean up the object.
    atomic_store(&record->State, SHMRecordClosed);

    if (record->Ops->CancelOperation != NULL) {
        status = record->Ops->CancelOperation(record);
        if (status != OS_EOK) {
            ERROR("__ExitRecord: CancelOperation resource %u failed: %u", record->Handle, status);
            return;
        }
    }

    status = __ReleaseObject(record, record->Ops->Cleanup);
    if (status != OS_EOK) {
        ERROR("__ExitRecord: object cleanup for resource %u failed: %u", record->Handle, status);
    }
}

static void
__DestroyRecord(
    _In_ void* resource)
{
    SHMRecord_t* record = resource;
    oserr_t      status;

    // Grant cleanup has normally cleared the object by now. If releasing it
    // fails here, keep the record allocated so nothing frees memory that might
    // still be in use.
    if (record->Ops->CancelOperation != NULL) {
        status = record->Ops->CancelOperation(record);
        if (status != OS_EOK) {
            ERROR("__DestroyRecord: CancelOperation resource %u failed: %u", record->Handle, status);
            return;
        }
    }

    status = __ReleaseObject(record, record->Ops->Cleanup);
    if (status != OS_EOK) {
        ERROR("__DestroyRecord: object cleanup for resource %u failed: %u", record->Handle, status);
        return;
    }
    kfree(record);
}

oserr_t
SHMRecordCreate(
    _In_  const SHMRecordOps_t* ops,
    _Out_ SHMRecord_t**         recordOut)
{
    SHMRecord_t* record;

    if (ops == NULL || recordOut == NULL) {
        ERROR("SHMRecordCreate: invalid arguments (ops=%p, recordOut=%p)", ops, recordOut);
        return OS_EINVALPARAMS;
    }

    record = kmalloc(sizeof(SHMRecord_t));
    if (record == NULL) {
        return OS_EOOM;
    }

    record->Ops = ops;
    record->Object = NULL;
    record->PendingOperation = NULL;
    atomic_init(&record->State, SHMRecordUpdating);

    record->Handle = CreateHandle(
        HandleTypeSHMAccess,
        __ExitRecord,
        __DestroyRecord,
        record
    );
    if (record->Handle == UUID_INVALID) {
        kfree(record);
        return OS_EOOM;
    }

    *recordOut = record;
    return OS_EOK;
}

static oserr_t
__BeginRecord(
    _In_     uuid_t                handle,
    _In_Opt_ const SHMRecordOps_t* ops,
    _In_     bool                  checkKind,
    _In_     enum SHMRecordKind    kind,
    _Out_    SHMRecord_t**         recordOut)
{
    SHMRecord_t*        record;
    enum SHMRecordState expected = SHMRecordIdle;
    oserr_t             status;

    status = AcquireHandle(handle, HandleTypeSHMAccess, (void**)&record);
    if (status != OS_EOK) {
        return status == OS_EUNKNOWN ? OS_EINVALPARAMS : status;
    }

    if ((ops != NULL && record->Ops != ops) ||
        (checkKind && !SHMRecordHasKind(record, kind))) {
        DestroyHandleChecked(handle, __func__);
        return OS_EINVALPARAMS;
    }

    if (!atomic_compare_exchange_strong(&record->State, &expected, SHMRecordUpdating)) {
        DestroyHandleChecked(handle, __func__);
        return expected == SHMRecordClosed ? OS_ENOENT : OS_EBUSY;
    }

    *recordOut = record;
    return OS_EOK;
}

oserr_t
SHMRecordBegin(
    _In_     uuid_t                handle,
    _In_Opt_ const SHMRecordOps_t* ops,
    _Out_    SHMRecord_t**         recordOut)
{
    return __BeginRecord(handle, ops, false, SHMRecordKindCustom, recordOut);
}

oserr_t
SHMRecordBeginKind(
    _In_  uuid_t             handle,
    _In_  enum SHMRecordKind kind,
    _Out_ SHMRecord_t**      recordOut)
{
    return __BeginRecord(handle, NULL, true, kind, recordOut);
}

oserr_t
SHMRecordDispatchBegin(
    _In_     SHMRecord_t*                           record,
    _In_     const struct SHMAccessBeginParameters* parameters,
    _In_Opt_ OSAsyncContext_t*                      async)
{
    if (record->Ops->Begin == NULL) {
        return OS_EINVALPARAMS;
    }
    return record->Ops->Begin(record, parameters, async);
}

oserr_t
SHMRecordDispatchEnd(
    _In_ SHMRecord_t*                         record,
    _In_ const struct SHMAccessEndParameters* parameters)
{
    if (record->Ops->End == NULL) {
        return OS_EINVALPARAMS;
    }
    return record->Ops->End(record, parameters);
}

void
SHMRecordEnd(
    _In_ SHMRecord_t* record)
{
    uuid_t handle = record->Handle;

    assert(SHMRecordGetPendingOperation(record) == NULL);
    SHMRecordPublish(record);
    DestroyHandleChecked(handle, __func__);
}

void
SHMRecordLeavePending(
    _In_ SHMRecord_t* record)
{
    uuid_t handle = record->Handle;

    // Leave State in SHMRecordUpdating so user calls return OS_EBUSY until
    // process exit runs CancelOperation on record->PendingOperation.
    assert(SHMRecordIsUpdating(record));
    assert(SHMRecordGetPendingOperation(record) != NULL);
    DestroyHandleChecked(handle, __func__);
}

oserr_t
SHMRecordRelease(
    _In_ SHMRecord_t* record)
{
    return __ReleaseObject(record, record->Ops->Release);
}

oserr_t
SHMRecordCleanup(
    _In_ SHMRecord_t* record)
{
    // Rollback after a failed setup runs on the thread that is still inside the
    // call, so no operation of the record's own can be pending. Only shutdown
    // may cancel a pending operation, and only after all threads of the caller
    // have stopped.
    assert(SHMRecordIsUpdating(record));
    assert(SHMRecordGetPendingOperation(record) == NULL);
    return __ReleaseObject(record, record->Ops->Cleanup);
}

void
SHMRecordRemove(
    _In_ SHMRecord_t* record)
{
    uuid_t handle = record->Handle;

    atomic_store(&record->State, SHMRecordClosed);
    DestroyHandleChecked(handle, __func__);
}
