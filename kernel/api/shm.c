/**
 * MollenOS
 *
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
 * Shared Memory Access System Calls
 */

#include <os/types/syscall.h>
#include <os/barrier.h>
#include <debug.h>
#include <handles/handle.h>
#include <memoryspace.h>
#include <shm/access.h>
#include <shm/record.h>

static oserr_t
__ReleaseCpu(
    _In_ SHMRecord_t* record)
{
    struct SHMAccess* access = SHMRecordDetachObject(record);
    oserr_t           status;

    status = SHMAccessDestroy(&access);
    SHMRecordAttachObject(record, access);
    return status;
}

static oserr_t
__CleanupCpu(
    _In_ SHMRecord_t* record)
{
    dma_mb();
    SHMAccessEnd(SHMRecordGetObject(record));
    return __ReleaseCpu(record);
}

static oserr_t
__EndCpu(
    _In_ SHMRecord_t*                         session,
    _In_ const struct SHMAccessEndParameters* parameters)
{
    struct SHMAccess* access = SHMRecordGetObject(session);

    if (parameters->Kind != SHMAccessCpu || parameters->Length != 0) {
        return OS_EINVALPARAMS;
    }
    return SHMAccessEndCpu(access);
}

static oserr_t
__BeginCpu(
    _In_ SHMRecord_t*                           session,
    _In_ const struct SHMAccessBeginParameters* parameters,
    _In_ OSAsyncContext_t*                      async)
{
    struct SHMAccessWait wait = {
        .Mode = parameters->Mode,
        .Async = async,
        .Deadline = &parameters->Deadline
    };
    struct SHMAccess* access = SHMRecordGetObject(session);
    oserr_t           status;

    if (parameters->Kind != SHMAccessCpu || parameters->Offset != 0 || parameters->Length != 0) {
        return OS_EINVALPARAMS;
    }

    status = SHMAccessBegin(
        access,
        0,
        SHMAccessGetLength(access),
        SHMAccessHolderCpu,
        parameters->Write ? SHMAccessModeWrite : SHMAccessModeRead,
        &wait
    );
    if (status == OS_EOK) {
        // Device writes were already synchronized when the device access
        // completed, so a barrier is all we need. Do not invalidate the cache
        // here, as other readers may share those lines and still need data
        // written by the CPU.
        dma_mb();
    }
    return status;
}

oserr_t
ScShmAccessBegin(
    _In_ OSAsyncContext_t*                      async,
    _In_ uuid_t                                 handle,
    _In_ const struct SHMAccessBeginParameters* userParameters)
{
    struct SHMAccessBeginParameters parameters;
    SHMRecord_t*                    record;
    oserr_t                         status;

    status = MemorySpaceCopyFromUser(
        &parameters,
        userParameters,
        sizeof(struct SHMAccessBeginParameters)
    );
    if (status != OS_EOK) {
        return status;
    }

    if (parameters.Mode != SHMWaitNonBlocking && parameters.Mode != SHMWaitUntilAvailable) {
        return OS_EINVALPARAMS;
    }

    if (parameters.Mode == SHMWaitUntilAvailable) {
        if (parameters.Deadline.Seconds < 0 || parameters.Deadline.Nanoseconds < 0 ||
            parameters.Deadline.Nanoseconds >= 1000000000) {
            return OS_EINVALPARAMS;
        }
    }

    status = SHMRecordBegin(handle, NULL, &record);
    if (status != OS_EOK) {
        return status;
    }

    status = SHMRecordDispatchBegin(record, &parameters, async);

    // If the wait moved to a background thread (OS_EFORKED), leave the record
    // pinned in Updating so that thread can finish and clean it up.
    if (status != OS_EFORKED) {
        if (status != OS_EOK && parameters.Mode == SHMWaitNonBlocking) {
            WARNING("ScShmAccessBegin: handle %u kind %u failed: %u",
                    handle, parameters.Kind, status);
        }
        SHMRecordEnd(record);
    }
    return status;
}

oserr_t
ScShmAccessEnd(
    _In_ uuid_t             handle,
    _In_ enum SHMAccessKind kind,
    _In_ size_t             completedLength)
{
    struct SHMAccessEndParameters parameters = {
        .Kind = kind,
        .Length = completedLength
    };
    SHMRecord_t* record;
    oserr_t      status;

    status = SHMRecordBegin(handle, NULL, &record);
    if (status != OS_EOK) {
        return status;
    }

    status = SHMRecordDispatchEnd(record, &parameters);
    if (status != OS_EOK) {
        WARNING("ScShmAccessEnd: handle %u kind %u failed: %u", handle, kind, status);
    }
    SHMRecordEnd(record);
    return status;
}

static const SHMRecordOps_t g_cpuOps = {
    .Kind = SHMRecordKindCpuAccess,
    .Release = __ReleaseCpu,
    .Cleanup = __CleanupCpu,
    .Begin = __BeginCpu,
    .End = __EndCpu
};

oserr_t
ScShmAccessCreate(
    _In_  uuid_t  shm,
    _In_  size_t  offset,
    _In_  size_t  length,
    _Out_ uuid_t* handleOut)
{
    SHMRecord_t*      record;
    struct SHMAccess* access = NULL;
    uuid_t            handle;
    oserr_t           status;
    oserr_t           cleanupStatus;

    status = SHMRecordCreate(&g_cpuOps, &record);
    if (status != OS_EOK) {
        return status;
    }

    status = SHMAccessCreate(shm, offset, length, &access);
    if (status != OS_EOK) {
        goto error;
    }

    SHMRecordAttachObject(record, access);
    handle = SHMRecordGetHandle(record);

    status = MemorySpaceCopyToUser(
        handleOut,
        &handle,
        sizeof(handle)
    );
    if (status != OS_EOK) {
        goto error;
    }
    SHMRecordPublish(record);
    return OS_EOK;

error:
    cleanupStatus = SHMRecordCleanup(record);
    if (cleanupStatus != OS_EOK) {
        ERROR("ScShmAccessCreate: cleanup of resource %u failed: %u",
              SHMRecordGetHandle(record), cleanupStatus);
    }
    SHMRecordRemove(record);
    return status;
}

oserr_t
ScResourceRelease(
    _In_ uuid_t handle)
{
    SHMRecord_t* record;
    oserr_t      status;

    TRACE("ScResourceRelease(handle=%u)", handle);

    status = SHMRecordBegin(handle, NULL, &record);
    if (status != OS_EOK) {
        return status;
    }

    status = SHMRecordRelease(record);
    if (status != OS_EOK) {
        WARNING(
            "ScResourceRelease: resource %u failed: %u; handle remains available",
            handle,
            status
        );
        SHMRecordEnd(record);
        return status;
    }

    SHMRecordRemove(record);

    // SHMRecordRemove dropped the initial reference. Now drop the one we got
    // from SHMRecordBegin.
    DestroyHandleChecked(handle, __func__);

    TRACE("ScResourceRelease: handle %u released", handle);
    return OS_EOK;
}
