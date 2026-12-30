/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * SD storage adapter: the request path and the entry points. See storage.h
 * for the interface. The adapter is split over three files that share
 * struct SDStorage through storage_private.h: this one, storage_identity.c
 * (serial, model and the stat descriptor) and storage_registration.c
 * (sys_storage register and unregister with filed).
 *
 * The life of a storage request. Each stage is one function below, defined
 * in this order under "The life of a request":
 * 
 * Schedule => Queue => Map => Begin => Transfer => Release => Recover => Finish
 *
 *   Schedule __Schedule, in the IPC job that received the request. Check the
 *            direction, the range and the arithmetic, and that the card is
 *            writable for a write. Take one of the SD_STORAGE_QUEUE_LIMIT
 *            places, or answer OS_EBUSY. Attach the client buffer with
 *            StorageAttachTransfer, copy the IPC message so it can be
 *            answered later, and hand the request to the worker with
 *            Schedule. Schedule keeps arrival order.
 *   Queue    __QueueRequest, on the worker. Append the request to the queue and
 *            start it when no other request runs.
 *   Map      __MapChunk. Map the next chunk with DMAMapSHMChunk: up to 1 MiB
 *            of original pages, or up to 128 KiB when the pages must be
 *            copied through the device pool. When the pool cannot spare even
 *            one sector, try again every 10 ms for at most 1 second.
 *   Begin    __BeginChunk. Start the DMA transfer without waiting. When
 *            another user of the shared memory is in the way, try again
 *            every 1 ms for at most 1 second.
 *   Transfer __TransferChunk. Sector I/O (sectors.h) for exactly the mapped
 *            sectors. Its result arrives in __OnChunkDone.
 *   Release  __ReleaseChunk. DMAEndTransfer with the confirmed bytes, which
 *            hands the memory back to the CPU, then DMAUnmap. A call that
 *            fails is tried again every 10 ms until it succeeds, and a call
 *            that succeeded is never repeated. Then go back to Map while
 *            sectors are left and nothing failed.
 *   Recover  __WaitForRecovery, only when the chunk failed on the card and
 *            the owner set SDStorageCallbacks_t.ChunkFailed. The request
 *            keeps its attachment and waits, and so does the queue behind
 *            it, until the owner has checked the card. SDStorageRecoveryDone
 *            then sends a read once more from Map, or goes on to Finish.
 *   Finish   __Finish. Release the attachment (tried again the same way),
 *            answer once with the sum of the confirmed sectors, free the
 *            request and start the next one.
 *
 * Only one request runs at a time, so a controller holds at most one chunk
 * mapping, and at most 128 KiB of the device pool, for payloads.
 *
 * Two things end a request early. A failed step records its error in Status
 * and goes on to Release and Finish, so the memory is always handed back
 * before the answer. A chunk that ends without proof that the controller
 * stopped (SDSectorIoNoStopProof) is the one exception: the controller
 * may still read or write the buffer, so __HoldChunk keeps the mapping and
 * the attachment, answers OS_EDEVFAULT and stops the adapter.
 *
 * Before each chunk, __TransferChunk checks that the card still has the media
 * generation the adapter was created for. A request for a card that has been
 * replaced therefore fails with OS_ENOENT and never reaches the new card,
 * whatever the owner does.
 *
 * Only __StartNext takes a request off the queue, in a loop. A request that
 * fails at once, for example after SDStorageStop or the media generation
 * check, ends inside that loop, and the next one starts in the next turn of
 * the loop instead of a nested call, so the stack does not grow with the
 * queue.
 *
 * Threading: __Schedule, SDStorageDescribe and SDStorageFlush run in any job.
 * They read only fields that never change after SDStorageCreate, and the two
 * atomic queue fields. Everything else runs on the controller worker.
 */

#include <ddk/dma/dma.h>
#include <os/syslog.h>
#include <gracht/server.h>
#include <ddk/storage/transfer.h>
#include <os/shm.h>
#include <stdlib.h>

#include <ctt_storage_service_server.h>

#include "storage_private.h"

// Chunk limits for DMAMapSHMChunk (see "Memory and address constraints" in
// docs/sdhci-driver-design.md). 1 MiB is the software command limit. 128 KiB
// is about 3% of the 4 MiB ARM64 device pool and 6% of the 2 MiB x86 pool.
// A chunk is always a whole number of sectors.
#define __CHUNK_DIRECT_LENGTH (1024U * 1024U)
#define __CHUNK_BOUNCE_LENGTH (128U * 1024U)

// ADMA2 needs addresses and lengths that are multiples of four
// (SDRequestData_t).
#define __DMA_ALIGNMENT 4U

// Wait for device pool memory when not even one sector can be mapped. A
// shortage clears when other drivers finish their transfers, which takes tens
// of milliseconds. 10 ms is about the time one 128 KiB chunk takes at default
// speed, which gives at most 100 more attempts in the 1 second budget.
#define __POOL_RETRY_DELAY_US 10000U
#define __POOL_WAIT_BUDGET_US 1000000U

// Wait for a conflicting user of the shared memory, such as a CPU access
// session on the same bytes, before the DMA transfer can begin. The client
// waits for this request, so a conflict is short. 1 second matches the time
// the client spends sending a busy request again.
#define __BEGIN_RETRY_DELAY_US 1000U
#define __BEGIN_WAIT_BUDGET_US 1000000U

// A failed DMAEndTransfer, DMAUnmap or SHMRelease is tried again after this
// delay, for as long as it takes. A failure is logged when it first happens
// and then once every __CLEANUP_LOG_INTERVAL attempts (every second).
#define __CLEANUP_RETRY_DELAY_US 10000U
#define __CLEANUP_LOG_INTERVAL   100U

// Where a request is. While a wait state is set, the adapter's retry item is
// scheduled and runs the next attempt.
enum __RequestState {
    // In the queue behind the running request.
    __RequestStateQueued,
    // Running: a step of its life runs now, or the sector I/O of its chunk.
    __RequestStateActive,
    // Waiting for device pool memory before DMAMapSHMChunk is tried again.
    __RequestStatePoolWait,
    // Waiting for a buffer conflict to clear before DMABeginTransfer.
    __RequestStateConflictWait,
    // Waiting before DMAEndTransfer or DMAUnmap is tried again.
    __RequestStateReleaseRetry,
    // Waiting before SHMRelease of the attachment is tried again.
    __RequestStateFinishRetry,
    // Waiting for SDStorageRecoveryDone after a chunk failed on the card.
    // Nothing is scheduled in this state. The owner ends it.
    __RequestStateRecoveryWait
};

// Where the current chunk of a request is. A chunk moves from None (or
// PoolShort) to Mapped, Transfer, Mapped and back to None. Release undoes the
// stages in reverse order, each call once.
enum __ChunkStage {
    // No chunk is mapped.
    __ChunkStageNone,
    // No chunk is mapped, and the device pool could not spare one sector.
    // The mapping is tried again (__WaitForPool), and WaitedUs counts.
    __ChunkStagePoolShort,
    // DMAMapSHMChunk succeeded and Mapping is set. No DMA transfer runs.
    __ChunkStageMapped,
    // DMABeginTransfer succeeded, and DMAEndTransfer has not yet.
    __ChunkStageTransfer
};

/**
 * @brief One transfer request, from queue until its answer.
 *
 * Holds the client buffer attachment for the whole request and at most one
 * chunk mapping at a time. Message is the copy of the IPC message, answered
 * once by __Answer.
 */
typedef struct __Request {
    struct __Request*     Next;
    SDStorage_t*          Adapter;
    // Carries the request from the queued job to the worker.
    SDWork_t              Arrival;
    enum __RequestState   State;
    enum SDDataDirection  Direction;
    uint64_t              FirstSector;
    uint32_t              SectorCount;
    // Sectors confirmed by finished chunks whose memory has been handed back.
    uint32_t              SectorsDone;
    // First error of the request. OS_EOK while everything succeeded.
    oserr_t               Status;

    // Client buffer attachment and the offset of the request inside it.
    OSHandle_t            Buffer;
    size_t                BufferOffset;

    // The current chunk. Mapping is set while ChunkStage is Mapped or
    // Transfer.
    enum __ChunkStage     ChunkStage;
    struct DMAMapping*    Mapping;
    uint32_t              ChunkSectors;
    uint32_t              ChunkConfirmed;

    // Microseconds spent in the current pool or conflict wait, counted from
    // the retry delays.
    uint32_t              WaitedUs;
    // Failed attempts of the current cleanup call.
    uint32_t              CleanupFailures;
    // The current chunk failed on the card (see __IsCardFailure), so the
    // owner may want to check the card before the request ends.
    bool                  CardFailed;
    // The request was already sent again after a recovery. It is never sent
    // a third time.
    bool                  RecoveryRetried;

    struct gracht_message Message[];
} __Request_t;

static const struct DMAChunkLimits g_chunkLimits = {
    .DirectLength = __CHUNK_DIRECT_LENGTH,
    .BounceLength = __CHUNK_BOUNCE_LENGTH,
    .BlockLength = SD_STORAGE_SECTOR_SIZE
};

static const struct DMAMapRequirements g_mapRequirements = {
    .AddressAlignment = __DMA_ALIGNMENT,
    .LengthAlignment = __DMA_ALIGNMENT
};

// The life of a request, in order. Defined in the same order further down.
static void __QueueRequest(SDWork_t* work);
static void __StartNext(SDStorage_t* adapter);
static void __MapChunk(SDStorage_t* adapter, __Request_t* request);
static void __BeginChunk(SDStorage_t* adapter, __Request_t* request);
static void __TransferChunk(SDStorage_t* adapter, __Request_t* request);
static void __OnChunkDone(SDSectorIo_t* io, oserr_t status, uint32_t sectorsConfirmed, void* context);
static void __ReleaseChunk(SDStorage_t* adapter, __Request_t* request);
static bool __WaitForRecovery(SDStorage_t* adapter, __Request_t* request);
static void __Finish(SDStorage_t* adapter, __Request_t* request);
static void __HoldChunk(SDStorage_t* adapter, __Request_t* request);

/////////////////////////////////////////////////////////////////////////////
// Helpers of the request life.

// Sends the answer of a request whose message was copied. Called exactly
// once per queued request. A failed send cannot be repeated, the client then
// sees a transport error, so it is only logged.
static void
__Answer(
    _In_ SDStorage_t* adapter,
    _In_ __Request_t* request)
{
    int status;

    status = ctt_storage_transfer_response(&request->Message[0], request->Status, request->SectorsDone);
    if (status != 0) {
        ERROR("SD storage %u: sending the answer for sector %llu failed: %i",
              adapter->Descriptor.DeviceID, (unsigned long long)request->FirstSector, status);
    }
}

// Answers a request that was never queued, from inside SDStorageTransfer.
static void
__TransferEnd(
    _In_ SDStorage_t*           adapter,
    _In_ struct gracht_message* message,
    _In_ oserr_t                status)
{
    int sent;

    sent = ctt_storage_transfer_response(message, status, 0);
    if (sent != 0) {
        ERROR("SD storage %u: sending the answer %u failed: %i", adapter->Descriptor.DeviceID, status, sent);
    }
}

// Records the first error of a request. Later errors do not replace it.
static void
__SetStatus(
    _In_ __Request_t* request,
    _In_ oserr_t      status)
{
    if (request->Status == OS_EOK) {
        request->Status = status;
    }
}

// Runs the running request's next attempt after delayUs, through the
// adapter's retry item. When Schedule fails the wait cannot happen, so
// false is returned and the caller fails the step.
static bool
__RetryLater(
    _In_ SDStorage_t*        adapter,
    _In_ __Request_t*        request,
    _In_ enum __RequestState state,
    _In_ uint32_t            delayUs)
{
    oserr_t oserr;

    request->State = state;
    oserr = adapter->Host->Operations->Schedule(adapter->Host, &adapter->Retry, delayUs);
    if (oserr != OS_EOK) {
        ERROR("SD storage %u: scheduling a retry failed: %u", adapter->Descriptor.DeviceID, oserr);
        return false;
    }
    return true;
}

// A cleanup call failed. Log the first failure and then one in every
// __CLEANUP_LOG_INTERVAL, and try again later. A cleanup call is never
// skipped, because the memory must be handed back before the answer. Schedule
// fails only for an item that is already scheduled or has no function, which
// cannot happen here. Should it happen anyway, the request keeps its memory
// and stays unanswered, and the error says why.
static void
__RetryCleanup(
    _In_ SDStorage_t*        adapter,
    _In_ __Request_t*        request,
    _In_ enum __RequestState state,
    _In_ const char*         call,
    _In_ oserr_t             oserr)
{
    if (request->CleanupFailures % __CLEANUP_LOG_INTERVAL == 0) {
        ERROR("SD storage %u: %s failed for sector %llu (attempt %u), trying again: %u",
              adapter->Descriptor.DeviceID, call, (unsigned long long)request->FirstSector,
              request->CleanupFailures + 1U, oserr);
    }

    request->CleanupFailures++;
    if (!__RetryLater(adapter, request, state, __CLEANUP_RETRY_DELAY_US)) {
        ERROR("SD storage %u: %s cannot be tried again, the request at sector %llu stays unanswered",
              adapter->Descriptor.DeviceID, call, (unsigned long long)request->FirstSector);
    }
}

// A cleanup call succeeded. Log it when it had failed before.
static void
__CleanupDone(
    _In_ SDStorage_t* adapter,
    _In_ __Request_t* request,
    _In_ const char*  call)
{
    if (request->CleanupFailures != 0) {
        NOTICE("SD storage %u: %s succeeded after %u failed attempts",
               adapter->Descriptor.DeviceID, call, request->CleanupFailures);
    }
    request->CleanupFailures = 0;
}

static oserr_t
__StopCause(
    _In_ SDStorage_t* adapter)
{
    return (oserr_t)atomic_load(&adapter->StopCause);
}

static bool
__Stopped(
    _In_ SDStorage_t* adapter)
{
    return __StopCause(adapter) != OS_EOK;
}

// Stops taking requests with cause, which must not be OS_EOK. The first
// cause stays: a later call changes nothing.
static void
__ShutdownQueue(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      cause)
{
    int accepting = (int)OS_EOK;

    (void)atomic_compare_exchange_strong(&adapter->StopCause, &accepting, (int)cause);
}

static enum DMADirection
__DmaDirection(
    _In_ enum SDDataDirection direction)
{
    return direction == SDDataRead ? DMAFromDevice : DMAToDevice;
}

// Tells the owner that a request starts after the adapter was idle.
static void
__NotifyBusy(
    _In_ SDStorage_t* adapter)
{
    if (adapter->Busy) {
        return;
    }

    adapter->Busy = true;
    if (adapter->Callbacks != NULL && adapter->Callbacks->Busy != NULL) {
        adapter->Callbacks->Busy(adapter, adapter->CallbackContext);
    }
}

// Tells the owner that the last request was answered.
static void
__NotifyIdle(
    _In_ SDStorage_t* adapter)
{
    if (!adapter->Busy) {
        return;
    }

    adapter->Busy = false;
    if (adapter->Callbacks != NULL && adapter->Callbacks->Idle != NULL) {
        adapter->Callbacks->Idle(adapter, adapter->CallbackContext);
    }
}

// The errors with which a chunk fails on the card itself: a timeout, a CRC,
// DMA or card error, a card in the wrong state, or a removed card. A
// cancelled chunk, a chunk without stop proof and a chunk the driver built
// wrongly are not among them, because checking the card does not help there.
static bool
__IsCardFailure(
    _In_ oserr_t status)
{
    return status == OS_ETIMEOUT || status == OS_EDEVFAULT || status == OS_EPROTOCOL || status == OS_ENOENT;
}

/////////////////////////////////////////////////////////////////////////////
// The life of a request.

// Schedule. Checks that need nothing but the fixed fields. Returns the
// answer for a request that must not be queued.
static oserr_t
__CheckRequest(
    _In_ SDStorage_t*                adapter,
    _In_ enum sys_transfer_direction direction,
    _In_ uint64_t                    firstSector,
    _In_ size_t                      sectorCount)
{
    uint64_t sectors = adapter->Descriptor.SectorCount;

    if (direction != SYS_TRANSFER_DIRECTION_READ && direction != SYS_TRANSFER_DIRECTION_WRITE) {
        return OS_EINVALPARAMS;
    }

    // StorageAttachTransfer needs a byte length that fits in 32 bits.
    if (sectorCount == 0 || sectorCount > UINT32_MAX / SD_STORAGE_SECTOR_SIZE) {
        return OS_EINVALPARAMS;
    }

    if (sectorCount > sectors || firstSector > sectors - sectorCount) {
        return OS_EINVALPARAMS;
    }

    if (direction == SYS_TRANSFER_DIRECTION_WRITE && adapter->WriteProtected) {
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

static oserr_t
__AllocateQueueSpot(
    _In_ SDStorage_t* adapter)
{
    unsigned int queued = atomic_load(&adapter->QueueCount);

    do {
        if (queued >= SD_STORAGE_QUEUE_LIMIT) {
            return OS_EBUSY;
        }
    } while (!atomic_compare_exchange_weak(&adapter->QueueCount, &queued, queued + 1U));

    // Checked after the place is taken, so SDStorageDestroy, which waits for
    // QueueCount to reach zero, cannot miss a request in this window.
    if (__Stopped(adapter)) {
        atomic_fetch_sub(&adapter->QueueCount, 1U);
        return __StopCause(adapter);
    }
    return OS_EOK;
}

static void
__FreeQueueSpot(
    _In_ SDStorage_t* adapter)
{
    atomic_fetch_sub(&adapter->QueueCount, 1U);
}

static __Request_t*
__CreateRequest(
    _In_ SDStorage_t*                adapter,
    _In_ struct gracht_message*      message,
    _In_ enum sys_transfer_direction direction,
    _In_ uint64_t                    firstSector,
    _In_ size_t                      sectorCount)
{
    __Request_t* request;

    request = calloc(1, sizeof(__Request_t) + GRACHT_MESSAGE_DEFERRABLE_SIZE(message));
    if (request == NULL) {
        return NULL;
    }

    request->Adapter = adapter;
    request->State = __RequestStateQueued;
    request->Direction = direction == SYS_TRANSFER_DIRECTION_WRITE ? SDDataWrite : SDDataRead;
    request->FirstSector = firstSector;
    request->SectorCount = (uint32_t)sectorCount;
    request->Status = OS_EOK;
    request->Buffer.ID = UUID_INVALID;
    request->Arrival.Function = __QueueRequest;
    request->Arrival.Context = request;
    return request;
}

// Undoes the admission of a request that never reached the worker: frees
// the request (NULL when it was never allocated), gives its queue place back
// and answers status at once. The buffer must not be attached any more.
static void
__RejectAdmitted(
    _In_ SDStorage_t*           adapter,
    _In_ struct gracht_message* message,
    _In_ __Request_t*           request,
    _In_ oserr_t                status)
{
    free(request);
    __FreeQueueSpot(adapter);
    __TransferEnd(adapter, message, status);
}

static void
__Schedule(
    _In_ SDStorage_t*                   adapter,
    _In_ struct gracht_message*         message,
    _In_ enum sys_transfer_direction    direction,
    _In_ uint64_t                       firstSector,
    _In_ size_t                         sectorCount,
    _In_ const struct sys_shm_transfer* buffer)
{
    __Request_t* request;
    oserr_t      oserr;

    oserr = __CheckRequest(adapter, direction, firstSector, sectorCount);
    if (oserr != OS_EOK) {
        __TransferEnd(adapter, message, oserr);
        return;
    }

    // With a full queue the client sends the request again later, so the
    // buffer is not attached.
    oserr = __AllocateQueueSpot(adapter);
    if (oserr != OS_EOK) {
        __TransferEnd(adapter, message, oserr);
        return;
    }

    request = __CreateRequest(adapter, message, direction, firstSector, sectorCount);
    if (request == NULL) {
        __RejectAdmitted(adapter, message, NULL, OS_EOOM);
        return;
    }

    oserr = StorageAttachTransfer(
        buffer,
        SD_STORAGE_SECTOR_SIZE,
        sectorCount,
        direction == SYS_TRANSFER_DIRECTION_WRITE,
        &request->Buffer,
        &request->BufferOffset
    );
    if (oserr != OS_EOK) {
        __RejectAdmitted(adapter, message, request, oserr);
        return;
    }

    gracht_server_defer_message(message, &request->Message[0]);
    oserr = adapter->Host->Operations->Schedule(adapter->Host, &request->Arrival, 0);
    if (oserr != OS_EOK) {
        ERROR("SD storage %u: handing the request to the worker failed: %u",
              adapter->Descriptor.DeviceID, oserr);
        oserr = SHMRelease(&request->Buffer);
        if (oserr != OS_EOK) {
            // The attachment is lost with the request. The kernel releases
            // it when the process exits.
            ERROR("SD storage %u: releasing the attachment failed: %u", adapter->Descriptor.DeviceID, oserr);
        }
        __RejectAdmitted(adapter, message, request, OS_EUNKNOWN);
    }
}

static void
__QueueRequest(
    _In_ SDWork_t* work)
{
    __Request_t* request = work->Context;
    SDStorage_t* adapter = request->Adapter;

    request->Next = NULL;
    if (adapter->QueueTail == NULL) {
        adapter->QueueHead = request;
    } else {
        adapter->QueueTail->Next = request;
    }
    adapter->QueueTail = request;
    __StartNext(adapter);
}

// Takes the request at the head of the queue and makes it the running one.
static __Request_t*
__TakeQueueHead(
    _In_ SDStorage_t* adapter)
{
    __Request_t* request = adapter->QueueHead;

    adapter->QueueHead = request->Next;
    if (adapter->QueueHead == NULL) {
        adapter->QueueTail = NULL;
    }
    request->Next = NULL;
    request->State = __RequestStateActive;
    adapter->Active = request;
    return request;
}

// Starts queued requests while none runs and the adapter is not paused.
// After SDStorageStop each request fails with the stop cause before any
// mapping, also while paused, so a stop always empties the queue. A request
// that ends before this function returns lets the loop start the next one.
// __Finish calls this function again when its request ends, so a call from
// inside the loop returns at once (StartLoop) and the loop goes on.
static void
__StartNext(
    _In_ SDStorage_t* adapter)
{
    __Request_t* request;

    if (adapter->StartLoop == SDStorageStartLoopRunning) {
        return;
    }

    adapter->StartLoop = SDStorageStartLoopRunning;
    while (adapter->Active == NULL && adapter->QueueHead != NULL && (!adapter->Paused || __Stopped(adapter))) {
        request = __TakeQueueHead(adapter);
        __NotifyBusy(adapter);
        if (__Stopped(adapter)) {
            __SetStatus(request, __StopCause(adapter));
            __Finish(adapter, request);
            continue;
        }
        __MapChunk(adapter, request);
    }
    adapter->StartLoop = SDStorageStartLoopIdle;

    if (adapter->Active == NULL && adapter->QueueHead == NULL) {
        __NotifyIdle(adapter);
    }
}

// Map. The device pool could not spare one sector. Wait 10 ms and try again,
// for at most 1 second counted from the first failed attempt, then fail the
// request with the mapping error unchanged. One message when the wait starts,
// one with its outcome.
static void
__WaitForPool(
    _In_ SDStorage_t* adapter,
    _In_ __Request_t* request,
    _In_ oserr_t      mapStatus)
{
    if (request->ChunkStage != __ChunkStagePoolShort) {
        request->ChunkStage = __ChunkStagePoolShort;
        request->WaitedUs = 0;
        WARNING("SD storage %u: device pool short at sector %llu, waiting up to %u ms: %u",
                adapter->Descriptor.DeviceID,
                (unsigned long long)(request->FirstSector + request->SectorsDone),
                __POOL_WAIT_BUDGET_US / 1000U, mapStatus);
    }
    if (request->WaitedUs >= __POOL_WAIT_BUDGET_US) {
        ERROR("SD storage %u: device pool still short after %u ms, failing the request: %u",
              adapter->Descriptor.DeviceID, request->WaitedUs / 1000U, mapStatus);
        request->ChunkStage = __ChunkStageNone;
        __SetStatus(request, mapStatus);
        __Finish(adapter, request);
        return;
    }

    request->WaitedUs += __POOL_RETRY_DELAY_US;
    if (!__RetryLater(adapter, request, __RequestStatePoolWait, __POOL_RETRY_DELAY_US)) {
        request->ChunkStage = __ChunkStageNone;
        __SetStatus(request, mapStatus);
        __Finish(adapter, request);
    }
}

// Map. The next chunk starts after the confirmed sectors. Its length is what
// is left, at most the chunk limit. DMAMapSHMChunk may map less, always
// whole sectors. A mapping that is not a whole, nonzero number of sectors
// within the request breaks the helper's contract and fails the request.
static void
__MapChunk(
    _In_ SDStorage_t* adapter,
    _In_ __Request_t* request)
{
    size_t  remaining = (size_t)(request->SectorCount - request->SectorsDone) * SD_STORAGE_SECTOR_SIZE;
    size_t  length = remaining < adapter->ChunkLimit ? remaining : adapter->ChunkLimit;
    size_t  mapped = 0;
    oserr_t oserr;

    request->State = __RequestStateActive;
    oserr = DMAMapSHMChunk(
        adapter->Host->DMAContext,
        &request->Buffer,
        request->BufferOffset + (size_t)request->SectorsDone * SD_STORAGE_SECTOR_SIZE,
        length,
        __DmaDirection(request->Direction),
        &g_mapRequirements,
        &g_chunkLimits,
        &request->Mapping,
        &mapped
    );
    if (oserr == OS_EOOM || oserr == OS_EBUFFER) {
        __WaitForPool(adapter, request, oserr);
        return;
    }
    if (request->ChunkStage == __ChunkStagePoolShort) {
        request->ChunkStage = __ChunkStageNone;
        NOTICE("SD storage %u: device pool wait ended after %u ms: %u",
               adapter->Descriptor.DeviceID, request->WaitedUs / 1000U, oserr);
    }
    if (oserr != OS_EOK) {
        ERROR("SD storage %u: mapping %llu bytes at sector %llu failed: %u", adapter->Descriptor.DeviceID,
              (unsigned long long)length, (unsigned long long)(request->FirstSector + request->SectorsDone), oserr);
        __SetStatus(request, oserr);
        __Finish(adapter, request);
        return;
    }

    request->ChunkStage = __ChunkStageMapped;
    if (mapped == 0 || mapped > length || (mapped % SD_STORAGE_SECTOR_SIZE) != 0) {
        ERROR("SD storage %u: DMAMapSHMChunk mapped %llu of %llu bytes, not whole sectors",
              adapter->Descriptor.DeviceID, (unsigned long long)mapped, (unsigned long long)length);
        __SetStatus(request, OS_EUNKNOWN);
        __ReleaseChunk(adapter, request);
        return;
    }
    request->ChunkSectors = (uint32_t)(mapped / SD_STORAGE_SECTOR_SIZE);
    request->ChunkConfirmed = 0;
    request->WaitedUs = 0;
    __BeginChunk(adapter, request);
}

// Begin. DMABeginTransfer covers the whole chunk. It never waits here
// (SHMWaitNonBlocking, which ignores the deadline argument). The finite
// deadline is the adapter's own: a conflict is tried again every 1 ms for at
// most 1 second, then the request fails with OS_ETIMEOUT. Any other error
// fails the request at once. The chunk is unmapped in both cases.
static void
__BeginChunk(
    _In_ SDStorage_t* adapter,
    _In_ __Request_t* request)
{
    size_t  length = (size_t)request->ChunkSectors * SD_STORAGE_SECTOR_SIZE;
    oserr_t oserr;

    request->State = __RequestStateActive;
    oserr = DMABeginTransfer(request->Mapping, 0, length, SHMWaitNonBlocking, NULL);
    if (oserr == OS_EOK) {
        request->ChunkStage = __ChunkStageTransfer;
        __TransferChunk(adapter, request);
        return;
    }

    if (oserr == OS_EBUSY && request->WaitedUs < __BEGIN_WAIT_BUDGET_US) {
        request->WaitedUs += __BEGIN_RETRY_DELAY_US;
        if (__RetryLater(adapter, request, __RequestStateConflictWait, __BEGIN_RETRY_DELAY_US)) {
            return;
        }
    }
    if (oserr == OS_EBUSY) {
        oserr = OS_ETIMEOUT;
    }
    ERROR("SD storage %u: beginning the DMA transfer at sector %llu failed after %u ms: %u",
          adapter->Descriptor.DeviceID, (unsigned long long)(request->FirstSector + request->SectorsDone),
          request->WaitedUs / 1000U, oserr);
    __SetStatus(request, oserr);
    __ReleaseChunk(adapter, request);
}

static void
__TransferChunk(
    _In_ SDStorage_t* adapter,
    _In_ __Request_t* request)
{
    const struct DMASegment* segments;
    uint32_t                 segmentCount = 0;
    oserr_t                  oserr;

    // The card may have been replaced or may be set up again right now.
    // Then this chunk must not reach it.
    if (adapter->Card->State != SDCardStateReady || adapter->Card->MediaGeneration != adapter->MediaGeneration) {
        WARNING("SD storage %u: the card of media generation %u is gone, failing the request at sector %llu",
                adapter->Descriptor.DeviceID, adapter->MediaGeneration,
                (unsigned long long)(request->FirstSector + request->SectorsDone));
        __SetStatus(request, OS_ENOENT);
        __ReleaseChunk(adapter, request);
        return;
    }

    segments = DMAMappingSegments(request->Mapping, &segmentCount);
    oserr = SDSectorIoStart(
        &adapter->Io,
        adapter->Card,
        request->Direction,
        request->FirstSector + request->SectorsDone,
        request->ChunkSectors,
        segments,
        segmentCount,
        __OnChunkDone,
        adapter
    );
    if (oserr != OS_EOK) {
        ERROR("SD storage %u: internal fault, the sector layer refused %u sectors in %u segments: %u",
              adapter->Descriptor.DeviceID, request->ChunkSectors, segmentCount, oserr);
        __SetStatus(request, oserr);
        __ReleaseChunk(adapter, request);
    }
}

static void
__OnChunkDone(
    _In_ SDSectorIo_t* io,
    _In_ oserr_t       status,
    _In_ uint32_t      sectorsConfirmed,
    _In_ void*         context)
{
    SDStorage_t* adapter = context;
    __Request_t* request = adapter->Active;

    if (SDSectorIoNoStopProof(io)) {
        __HoldChunk(adapter, request);
        return;
    }

    // OS_EINVALPARAMS comes only from a request the host refused, for
    // example because the mapping has more segments than its descriptor
    // table. Nothing was sent, and the driver built a request it should not.
    if (status == OS_EINVALPARAMS) {
        ERROR("SD storage %u: internal fault, the host refused a chunk of %u sectors",
              adapter->Descriptor.DeviceID, request->ChunkSectors);
    }

    // SDStorageAbort stopped this chunk. The client gets the stop cause.
    if (status == OS_ECANCELLED && __Stopped(adapter)) {
        status = __StopCause(adapter);
    }

    request->CardFailed = __IsCardFailure(status);
    if (status != OS_EOK) {
        __SetStatus(request, status);
    }

    // The sector layer never confirms more than the chunk. Should it, no
    // sector of the chunk is counted, so the client is never told about
    // data that was not moved.
    request->ChunkConfirmed = sectorsConfirmed;
    if (sectorsConfirmed > request->ChunkSectors) {
        ERROR("SD storage %u: internal fault, %u of %u sectors confirmed at sector %llu, counting none",
              adapter->Descriptor.DeviceID, sectorsConfirmed, request->ChunkSectors,
              (unsigned long long)(request->FirstSector + request->SectorsDone));
        request->ChunkConfirmed = 0;
    }
    __ReleaseChunk(adapter, request);
}

// Release. DMAEndTransfer with the confirmed bytes, so only those are copied
// back to the client, then DMAUnmap. Each call is made until it succeeds and
// never again after that. Then the next chunk, while sectors are left and
// nothing failed or stopped the adapter.
static void
__ReleaseChunk(
    _In_ SDStorage_t* adapter,
    _In_ __Request_t* request)
{
    oserr_t oserr;

    request->State = __RequestStateActive;
    if (request->ChunkStage == __ChunkStageTransfer) {
        oserr = DMAEndTransfer(request->Mapping, (size_t)request->ChunkConfirmed * SD_STORAGE_SECTOR_SIZE);
        if (oserr != OS_EOK) {
            __RetryCleanup(adapter, request, __RequestStateReleaseRetry, "DMAEndTransfer", oserr);
            return;
        }

        __CleanupDone(adapter, request, "DMAEndTransfer");
        request->ChunkStage = __ChunkStageMapped;
        request->SectorsDone += request->ChunkConfirmed;
    }

    if (request->ChunkStage == __ChunkStageMapped) {
        oserr = DMAUnmap(&request->Mapping);
        if (oserr != OS_EOK) {
            __RetryCleanup(adapter, request, __RequestStateReleaseRetry, "DMAUnmap", oserr);
            return;
        }
        __CleanupDone(adapter, request, "DMAUnmap");
        request->ChunkStage = __ChunkStageNone;
    }

    if (request->CardFailed && __WaitForRecovery(adapter, request)) {
        return;
    }

    if (request->Status != OS_EOK || request->SectorsDone == request->SectorCount) {
        __Finish(adapter, request);
        return;
    }

    if (__Stopped(adapter)) {
        __SetStatus(request, __StopCause(adapter));
        __Finish(adapter, request);
        return;
    }

    __MapChunk(adapter, request);
}

// Recover. The chunk failed on the card and its memory is handed back. With
// an owner that wants to know, the request waits here, with its attachment,
// until SDStorageRecoveryDone or SDStorageStop. Nothing else starts
// meanwhile, because the request stays the running one. Returns false when
// there is no owner callback or the adapter has stopped. The request then
// goes on to Finish and fails with the chunk's error.
static bool
__WaitForRecovery(
    _In_ SDStorage_t* adapter,
    _In_ __Request_t* request)
{
    if (adapter->Callbacks == NULL || adapter->Callbacks->ChunkFailed == NULL || __Stopped(adapter)) {
        return false;
    }

    NOTICE("SD storage %u: %s at sector %llu failed with %u, waiting for the card check",
           adapter->Descriptor.DeviceID, request->Direction == SDDataRead ? "read" : "write",
           (unsigned long long)(request->FirstSector + request->SectorsDone), request->Status);
    
    // The state is set first: the owner may end the wait from inside the call.
    request->State = __RequestStateRecoveryWait;
    adapter->Callbacks->ChunkFailed(adapter, request->Direction, request->Status, adapter->CallbackContext);
    return true;
}

// Finish. Releases the attachment, which is kept until every chunk has been
// mapped and released, then answers, frees the request and starts the next.
static void
__Finish(
    _In_ SDStorage_t* adapter,
    _In_ __Request_t* request)
{
    oserr_t oserr;

    request->State = __RequestStateActive;

    oserr = SHMRelease(&request->Buffer);
    if (oserr != OS_EOK) {
        __RetryCleanup(adapter, request, __RequestStateFinishRetry, "SHMRelease", oserr);
        return;
    }
    __CleanupDone(adapter, request, "SHMRelease");

    __Answer(adapter, request);
    adapter->Active = NULL;
    free(request);
    __FreeQueueSpot(adapter);
    __StartNext(adapter);
}

// The chunk ended without proof that the controller stopped using its
// buffer. Ending the DMA transfer or unmapping could hand memory back that
// the controller still writes, so the mapping and the attachment stay as
// they are, on the Held list. Nothing takes a request off that list again,
// so the memory stays mapped and attached for the life of the module, and
// SDStorageDestroy refuses with OS_EBUSY. The client gets OS_EDEVFAULT with
// the sectors of the earlier chunks. The adapter takes no more work, and the
// queued requests fail with OS_EDEVFAULT.
static void
__HoldChunk(
    _In_ SDStorage_t* adapter,
    _In_ __Request_t* request)
{
    ERROR("SD storage %u: the controller did not prove that it stopped, keeping the mapping at sector %llu "
          "and stopping the disk", adapter->Descriptor.DeviceID,
          (unsigned long long)(request->FirstSector + request->SectorsDone));
    __ShutdownQueue(adapter, OS_EDEVFAULT);
    __SetStatus(request, OS_EDEVFAULT);
    __Answer(adapter, request);

    request->Next = adapter->Held;
    adapter->Held = request;
    adapter->Active = NULL;
    __FreeQueueSpot(adapter);
    __StartNext(adapter);
}

// The retry item is due. Continue the running request where it waited.
static void
__OnRetry(
    _In_ SDWork_t* work)
{
    SDStorage_t* adapter = work->Context;
    __Request_t* request = adapter->Active;

    // The item is scheduled only for the running request.
    if (request == NULL) {
        ERROR("SD storage %u: retry without a running request", adapter->Descriptor.DeviceID);
        return;
    }
    switch (request->State) {
        case __RequestStatePoolWait:
            __MapChunk(adapter, request);
            break;
        case __RequestStateConflictWait:
            __BeginChunk(adapter, request);
            break;
        case __RequestStateReleaseRetry:
            __ReleaseChunk(adapter, request);
            break;
        case __RequestStateFinishRetry:
            __Finish(adapter, request);
            break;
        default:
            ERROR("SD storage %u: retry in state %u ignored", adapter->Descriptor.DeviceID, request->State);
            break;
    }
}

/////////////////////////////////////////////////////////////////////////////
// Entry points.

oserr_t
SDStorageCreate(
    _In_  SDCard_t*                    card,
    _In_  const SDStorageParameters_t* parameters,
    _Out_ SDStorage_t**                adapterOut)
{
    SDStorage_t* adapter;
    SDHost_t*    host;
    size_t       hostLimit;
    oserr_t      oserr;

    if (card == NULL || parameters == NULL || adapterOut == NULL) {
        return OS_EINVALPARAMS;
    }
    host = card->Host;
    if (card->State != SDCardStateReady || host == NULL || host->Operations == NULL ||
        host->DMAContext == NULL || host->Limits.MaximumBlockSize < SD_STORAGE_SECTOR_SIZE ||
        host->Limits.MaximumBlockCount == 0) {
        return OS_EINVALPARAMS;
    }

    adapter = calloc(1, sizeof(SDStorage_t));
    if (adapter == NULL) {
        return OS_EOOM;
    }
    adapter->Card = card;
    adapter->Host = host;
    adapter->WriteProtected = card->WriteProtected;
    adapter->MediaGeneration = parameters->MediaGeneration;
    adapter->Callbacks = parameters->Callbacks;
    adapter->CallbackContext = parameters->CallbackContext;

    // One chunk is one command, so it also stays within the host's block
    // count limit.
    hostLimit = (size_t)host->Limits.MaximumBlockCount * SD_STORAGE_SECTOR_SIZE;
    adapter->ChunkLimit = hostLimit < __CHUNK_DIRECT_LENGTH ? hostLimit : __CHUNK_DIRECT_LENGTH;

    oserr = SDStorageFillDescriptor(adapter, parameters);
    if (oserr != OS_EOK) {
        free(adapter);
        return oserr;
    }

    atomic_init(&adapter->StopCause, (int)OS_EOK);
    atomic_init(&adapter->QueueCount, 0U);
    adapter->StartLoop = SDStorageStartLoopIdle;
    adapter->Retry.Function = __OnRetry;
    adapter->Retry.Context = adapter;
    SDStorageRegistrationInitialize(adapter);

    NOTICE("SD storage %u: disk %s, %llu sectors, %s, %s, %u Hz%s", adapter->Descriptor.DeviceID,
           adapter->Descriptor.Serial, (unsigned long long)adapter->Descriptor.SectorCount,
           SDCardDataLinesText(card->Width), SDCardTimingText(card->Timing), card->ClockHz,
           adapter->WriteProtected ? ", write protected" : "");
    *adapterOut = adapter;
    return OS_EOK;
}

oserr_t
SDStorageDestroy(
    _In_ SDStorage_t* adapter)
{
    if (adapter == NULL) {
        return OS_EOK;
    }
    if (!__Stopped(adapter) || atomic_load(&adapter->QueueCount) != 0 || adapter->Active != NULL ||
        adapter->QueueHead != NULL || adapter->Held != NULL ||
        adapter->Registration.State == SDStorageRegistering ||
        adapter->Registration.State == SDStorageUnregistering) {
        return OS_EBUSY;
    }
    free(adapter);
    return OS_EOK;
}

oserr_t
SDStorageDescribe(
    _In_  SDStorage_t*         adapter,
    _Out_ StorageDescriptor_t* descriptorOut)
{
    if (adapter == NULL || descriptorOut == NULL) {
        return OS_EINVALPARAMS;
    }
    *descriptorOut = adapter->Descriptor;
    return OS_EOK;
}

void
SDStorageTransfer(
    _In_ SDStorage_t*                   adapter,
    _In_ struct gracht_message*         message,
    _In_ enum sys_transfer_direction    direction,
    _In_ uint64_t                       firstSector,
    _In_ size_t                         sectorCount,
    _In_ const struct sys_shm_transfer* buffer)
{
    int sent;

    if (message == NULL) {
        ERROR("SD storage: transfer request without a message, nothing to answer");
        return;
    }
    if (adapter == NULL) {
        ERROR("SD storage: transfer request without an adapter, answering %u", OS_EINVALPARAMS);
        sent = ctt_storage_transfer_response(message, OS_EINVALPARAMS, 0);
        if (sent != 0) {
            ERROR("SD storage: sending the answer %u failed: %i", OS_EINVALPARAMS, sent);
        }
        return;
    }

    if (buffer == NULL) {
        __TransferEnd(adapter, message, OS_EINVALPARAMS);
        return;
    }
    __Schedule(adapter, message, direction, firstSector, sectorCount, buffer);
}

oserr_t
SDStorageFlush(
    _In_ SDStorage_t* adapter)
{
    if (adapter == NULL) {
        return OS_EINVALPARAMS;
    }

    // Neither card kind runs with a volatile write cache. MMC setup turns an
    // eMMC cache off (CACHE_CTRL, see mmc_setup.c), and SD setup never turns
    // on the cache of an SD card, which is off after power-up. A write is
    // answered only after the card has programmed it, so there is nothing
    // left to flush. A stopped adapter answers with its stop cause, as a
    // transfer would.
    return __StopCause(adapter);
}

// Ends a wait of the running request early. A request that waits for the
// owner's card check has handed its chunk back and fails with its own error.
// A request that waits for pool memory has no mapping and goes straight to
// Finish. A request that waits for a buffer conflict has a mapping without a
// transfer, which Release unmaps. CancelWork fails only when the item is not
// scheduled, which the wait states rule out. Should it fail anyway, the
// request goes on when its retry runs and sees the stop there.
static void
__EndWait(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      cause)
{
    __Request_t* request = adapter->Active;
    oserr_t      oserr;

    if (request->State == __RequestStateRecoveryWait) {
        request->State = __RequestStateActive;
        __Finish(adapter, request);
        return;
    }
    if (request->State != __RequestStatePoolWait && request->State != __RequestStateConflictWait) {
        return;
    }
    oserr = adapter->Host->Operations->CancelWork(adapter->Host, &adapter->Retry);
    if (oserr != OS_EOK) {
        ERROR("SD storage %u: removing the retry of the request at sector %llu failed in state %u: %u",
              adapter->Descriptor.DeviceID, (unsigned long long)request->FirstSector,
              (unsigned int)request->State, oserr);
        return;
    }

    __SetStatus(request, cause);
    if (request->State == __RequestStatePoolWait) {
        NOTICE("SD storage %u: device pool wait ended by a stop after %u ms",
               adapter->Descriptor.DeviceID, request->WaitedUs / 1000U);
        request->ChunkStage = __ChunkStageNone;
        __Finish(adapter, request);
        return;
    }
    __ReleaseChunk(adapter, request);
}

void
SDStorageStop(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      cause)
{
    if (adapter == NULL) {
        return;
    }
    if (cause == OS_EOK) {
        cause = OS_ECANCELLED;
    }
    if (!__Stopped(adapter)) {
        NOTICE("SD storage %u: stopping, queued requests fail with %u", adapter->Descriptor.DeviceID, cause);
    }
    __ShutdownQueue(adapter, cause);

    // The running request either ends its wait now, or notices the stop
    // after its current chunk. With none running, the queue drains at once,
    // each request answered with the stop cause.
    if (adapter->Active != NULL) {
        __EndWait(adapter, __StopCause(adapter));
        return;
    }
    __StartNext(adapter);
}

void
SDStorageAbort(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      cause)
{
    oserr_t oserr;

    if (adapter == NULL) {
        return;
    }
    SDStorageStop(adapter, cause);

    // Only a request in its sector I/O is left running after the stop. A
    // request in a cleanup retry must finish that cleanup. The cancelled
    // chunk ends through __OnChunkDone, maybe before SDSectorIoCancel
    // returns, and only once the host has proven that it stopped.
    if (adapter->Active == NULL || adapter->Active->State != __RequestStateActive) {
        return;
    }
    oserr = SDSectorIoCancel(&adapter->Io);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        ERROR("SD storage %u: stopping the running chunk failed: %u", adapter->Descriptor.DeviceID, oserr);
    }
}

oserr_t
SDStoragePause(
    _In_ SDStorage_t* adapter)
{
    if (adapter == NULL) {
        return OS_EINVALPARAMS;
    }
    if (adapter->Active != NULL) {
        return OS_EBUSY;
    }
    adapter->Paused = true;
    return OS_EOK;
}

void
SDStorageResume(
    _In_ SDStorage_t* adapter)
{
    if (adapter == NULL) {
        return;
    }
    adapter->Paused = false;
    __StartNext(adapter);
}

// Whether a request may be sent once more after the card works again. A read
// may, once. A write may not: the card may have stored part of it, and
// sending it again could store different data over sectors that a later
// write has already changed.
static bool
__MaySendAgain(
    _In_ const __Request_t* request)
{
    return request->Direction == SDDataRead && !request->RecoveryRetried;
}

oserr_t
SDStorageRecoveryDone(
    _In_ SDStorage_t* adapter,
    _In_ bool         cardBack)
{
    __Request_t* request;

    if (adapter == NULL) {
        return OS_EINVALPARAMS;
    }
    request = adapter->Active;
    if (request == NULL || request->State != __RequestStateRecoveryWait) {
        return OS_ENOENT;
    }

    request->State = __RequestStateActive;
    request->CardFailed = false;
    if (cardBack && __MaySendAgain(request) && !__Stopped(adapter)) {
        NOTICE("SD storage %u: card is back, reading again from sector %llu", adapter->Descriptor.DeviceID,
               (unsigned long long)(request->FirstSector + request->SectorsDone));
        request->RecoveryRetried = true;
        request->Status = OS_EOK;
        __MapChunk(adapter, request);
        return OS_EOK;
    }
    __Finish(adapter, request);
    return OS_EOK;
}

bool
SDStorageMemoryInUse(
    _In_ SDStorage_t* adapter)
{
    return adapter != NULL && adapter->Held != NULL;
}
