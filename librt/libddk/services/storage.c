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
 */

#include <ddk/storage-transfer.h>
#include <internal/_gracht.h>
#include <internal/_shm_transfer.h>
#include <internal/_utils.h>
#include <gracht/link/vali.h>
#include <os/usched/job.h>
#include <time.h>
#include <ctt_storage_service_client.h>

// A storage driver answers a transfer or a flush with OS_EBUSY when it has no
// room for the request right now, for example when its request queue is
// full. The request is sent again every STORAGE_BUSY_RETRY_DELAY_MS
// milliseconds, at most STORAGE_BUSY_RETRY_COUNT times. That gives the driver
// 1 second in total to make room before the caller gets OS_EBUSY.
#define STORAGE_BUSY_RETRY_DELAY_MS 20
#define STORAGE_BUSY_RETRY_COUNT    50

// Sends one request to the driver and waits for its answer. Called once per
// attempt by __SendWithBusyRetry. context is the request description.
// driverBusy is set when the driver answered OS_EBUSY, and is false for every
// local or IPC failure.
typedef oserr_t (*__StorageAttemptFn)(
    _In_  void* context,
    _Out_ bool* driverBusy);

// The arguments of one StorageTransfer call. Completed receives the sector
// count of the last attempt.
typedef struct __TransferRequest {
    uuid_t              DriverID;
    uuid_t              DeviceID;
    uuid_t              BufferID;
    size_t              Offset;
    const UInteger64_t* Sector;
    size_t              SectorSize;
    size_t              Count;
    bool                Write;
    size_t*             Completed;
} __TransferRequest_t;

// The arguments of one StorageFlush call.
typedef struct __FlushRequest {
    uuid_t DriverID;
    uuid_t DeviceID;
} __FlushRequest_t;

// Sends one transfer request to the driver and waits for its answer. The
// grant token for the buffer range is created here and revoked before
// returning, so each attempt uses its own token.
static oserr_t
__TryTransfer(
    _In_  void* context,
    _Out_ bool* driverBusy)
{
    const __TransferRequest_t* request = context;
    struct vali_link_message   msg = VALI_MSG_INIT_HANDLE(request->DriverID);
    struct sys_shm_transfer    description;
    SHMTransfer_t              transfer;
    size_t                     result = 0;
    oserr_t                    status;

    *request->Completed = 0;
    *driverBusy = false;

    status = __SHMTransferCreate(
        request->BufferID,
        request->Offset,
        request->Count * request->SectorSize,
        request->Write ? GrantTokenScopeRead : GrantTokenScopeRead | GrantTokenScopeWrite,
        &transfer
    );
    if (status != OS_EOK) {
        return status;
    }

    status = __ToSysSHMTransfer(&transfer, &description);
    if (status != OS_EOK) {
        goto cleanup;
    }

    if (ctt_storage_transfer(GetGrachtClient(), &msg.base, request->DeviceID,
                             request->Write ? SYS_TRANSFER_DIRECTION_WRITE : SYS_TRANSFER_DIRECTION_READ,
                             request->Sector->u.LowPart, request->Sector->u.HighPart,
                             &description, request->Count) != 0) {
        status = OS_EUNKNOWN;
        goto cleanup;
    }

    status = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (status != OS_EOK) {
        goto cleanup;
    }

    if (ctt_storage_transfer_result(GetGrachtClient(), &msg.base, &status, &result) != 0 ||
        result > request->Count) {
        status = OS_EPROTOCOL;
        goto cleanup;
    }

    *request->Completed = result;
    *driverBusy = status == OS_EBUSY;

cleanup:
    OSGrantTokenRevoke(transfer.Token.ControlHandleID);
    return status;
}

// Sends one flush request to the driver and waits for its answer. A flush
// carries no buffer, so no grant token is needed.
static oserr_t
__TryFlush(
    _In_  void* context,
    _Out_ bool* driverBusy)
{
    const __FlushRequest_t*  request = context;
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(request->DriverID);
    oserr_t                  status;

    *driverBusy = false;

    if (ctt_storage_flush(GetGrachtClient(), &msg.base, request->DeviceID) != 0) {
        return OS_EUNKNOWN;
    }

    status = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_storage_flush_result(GetGrachtClient(), &msg.base, &status) != 0) {
        return OS_EPROTOCOL;
    }

    *driverBusy = status == OS_EBUSY;
    return status;
}

// Puts the calling job to sleep for STORAGE_BUSY_RETRY_DELAY_MS. Callers run
// in usched jobs (filed and the filesystem modules), so other jobs in the
// process keep running while this one waits.
static oserr_t
__RetryDelay(void)
{
    struct timespec now;
    struct timespec wakeUp;

    struct timespec delay = {
        .tv_sec = 0,
        .tv_nsec = STORAGE_BUSY_RETRY_DELAY_MS * NSEC_PER_MSEC
    };

    if (timespec_get(&now, TIME_MONOTONIC) != TIME_MONOTONIC) {
        return OS_EUNKNOWN;
    }

    timespec_add(&now, &delay, &wakeUp);
    if (usched_job_sleep(&wakeUp) != 0) {
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Sends a request with attempt until the driver gives an answer other than
// OS_EBUSY, or until the retry budget is used up. Only a busy answer from the
// driver is tried again. A local failure, an IPC failure or any other driver
// result goes straight to the caller.
static oserr_t
__SendWithBusyRetry(
    _In_ __StorageAttemptFn attempt,
    _In_ void*              context)
{
    for (int  retries = 0; ; retries++) {
        bool    driverBusy;
        oserr_t status = attempt(context, &driverBusy);
        if (!driverBusy || retries == STORAGE_BUSY_RETRY_COUNT) {
            return status;
        }

        status = __RetryDelay();
        if (status != OS_EOK) {
            return status;
        }
    }
}

oserr_t
StorageTransfer(
    _In_  uuid_t              driverID,
    _In_  uuid_t              deviceID,
    _In_  uuid_t              bufferID,
    _In_  size_t              offset,
    _In_  const UInteger64_t* sector,
    _In_  size_t              sectorSize,
    _In_  size_t              count,
    _In_  bool                write,
    _Out_ size_t*             completed)
{
    __TransferRequest_t request = {
        .DriverID   = driverID,
        .DeviceID   = deviceID,
        .BufferID   = bufferID,
        .Offset     = offset,
        .Sector     = sector,
        .SectorSize = sectorSize,
        .Count      = count,
        .Write      = write,
        .Completed  = completed
    };

    // reset even on failures
    *completed = 0;

    if (count == 0) {
        return OS_EOK;
    }

    if (sectorSize == 0 || count > UINT32_MAX / sectorSize) {
        return OS_EINVALPARAMS;
    }

    // completed always holds the sector count of the last attempt.
    return __SendWithBusyRetry(__TryTransfer, &request);
}

oserr_t
StorageFlush(
    _In_ uuid_t driverID,
    _In_ uuid_t deviceID)
{
    __FlushRequest_t request = {
        .DriverID = driverID,
        .DeviceID = deviceID
    };

    return __SendWithBusyRetry(__TryFlush, &request);
}
