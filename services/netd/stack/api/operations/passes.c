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
 *
 * The worker side of the socket operation engine: its work source and the
 * passes that the stack worker runs. Each pass does one piece of work: it
 * finishes a closing endpoint, calls a Cancel handler, delivers a completion
 * or starts an operation. A pass takes the lock, looks at its own list and
 * keeps the lock until it has taken the entry it works on. Handlers and hooks
 * are always called outside the lock. See operation.h for what each of them
 * may do.
 */

#include <ddk/utils.h>

#include "operations-private.h"

// Copies what a handler is told about an operation.
static void
__SnapshotLocked(
    _In_  const NetOpEngine_t* engine,
    _In_  uint32_t             index,
    _Out_ NetOperation_t*      operationOut)
{
    const NetOpRecord_t*         op = &engine->Ops[index];
    const NetOpEndpointRecord_t* endpoint = &engine->Endpoints[op->EndpointIndex];

    operationOut->Ref = (NetOpRef_t) { index, op->Generation };
    operationOut->EndpointKey = endpoint->Key;
    operationOut->Client = engine->Clients[endpoint->ClientIndex].Id;
    operationOut->Request = op->Request;
}

// Cancels every operation of the first closing endpoint, and frees the
// endpoint if nothing is left. An endpoint that still has records is listed
// again by the last record that is freed. Returns false if no endpoint was
// waiting.
static bool
__RunClosing(
    _In_ NetOpEngine_t* engine)
{
    NetOpEndpointRecord_t* endpoint;
    uint32_t               index;
    uint32_t               current;
    uint32_t               next;
    uint64_t               key;

    NetOpLock(engine);
    if (NetIndexListIsEmpty(&engine->ClosingList)) {
        NetOpUnlock(engine);
        return false;
    }

    index = NetOpClosingListPopLocked(engine);
    endpoint = &engine->Endpoints[index];
    endpoint->State = NET_OP_ENDPOINT_DRAINING;
    for (next = endpoint->Ops.Head; next != NET_SLOT_NONE;) {
        current = next;
        next = engine->EndpointLinks[current].Next;
        NetOpRequestCancelLocked(engine, current);
    }

    if (endpoint->OpCount != 0) {
        // The endpoint waits for its operations to end and for their results
        // to be dropped.
        NetOpUnlock(engine);
        return true;
    }

    key = endpoint->Key;
    NetOpReleaseEndpointLocked(engine, index);
    NetOpUnlock(engine);

    engine->Config.Hooks.Released(engine->Config.Hooks.Context, key);
    return true;
}

// Calls the Cancel handler of the first operation on the cancel list, once. A
// protocol that is still draining ends the operation through NetOpComplete
// after it released its resources. Returns false if the list was empty.
static bool
__RunCancel(
    _In_ NetOpEngine_t* engine,
    _In_ uint64_t       now)
{
    NetOperation_t operation;
    NetOpCancel_t  handler;
    uint32_t       transferred = 0;
    uint32_t       index;
    oserr_t        status;

    NetOpLock(engine);
    index = engine->CancelList.Head;
    if (index == NET_SLOT_NONE) {
        NetOpUnlock(engine);
        return false;
    }

    // Only PENDING operations are on the list, and an operation that ends
    // leaves it, so this one is still PENDING.
    NetOpCancelListRemoveLocked(engine, index);
    engine->Ops[index].CancelState = NET_OP_CANCEL_STARTED;
    __SnapshotLocked(engine, index, &operation);
    handler = engine->Handlers[operation.Request.Type].Cancel;
    NetOpUnlock(engine);

    // A type without a Cancel handler has nothing to release, so its operation
    // ends right away.
    if (handler != NULL) {
        status = handler(engine->Config.Hooks.Context, now, &operation, &transferred);
        if (status == OS_EINPROGRESS) {
            // The protocol ends the operation through NetOpComplete.
            return true;
        }
        if (status != OS_EOK) {
            ERROR("NET-OP: cancel handler for operation %u returned %u, waiting for completion", index, status);
            return true;
        }
    }

    // The protocol may have ended the operation by itself while the handler
    // ran.
    NetOpLock(engine);
    if (engine->Ops[index].Generation == operation.Ref.Generation &&
        engine->Ops[index].State == NET_OP_PENDING) {
        NetOpCompleteLocked(engine, index, OS_ECANCELLED, transferred);
    }
    NetOpUnlock(engine);
    return true;
}

// Finds the first completion whose endpoint is not held back. Returns
// NET_SLOT_NONE if there is none.
static uint32_t
__FirstDeliverableLocked(
    _In_ const NetOpEngine_t* engine)
{
    uint32_t index;

    for (index = engine->DoneList.Head; index != NET_SLOT_NONE; index = engine->QueueLinks[index].Next) {
        if (!engine->Endpoints[engine->Ops[index].EndpointIndex].Blocked) {
            return index;
        }
    }
    return NET_SLOT_NONE;
}

// Handles a consumer that had no room. The completion stays in its record, and
// the endpoint is held back until NetOpDeliverResume.
static void
__DeferDeliveryLocked(
    _In_ NetOpEngine_t*         engine,
    _In_ NetOpEndpointRecord_t* endpoint)
{
    // A resume during Deliver means the consumer may have made room after the
    // hook checked for it, so the next pass tries again. An endpoint that was
    // closed during Deliver drops its completions and is never held back.
    if (!NetOpEndpointIsClosing(endpoint) && !endpoint->ResumeRequested) {
        endpoint->Blocked = true;
        engine->Deliverable -= endpoint->DoneCount;
    }
    engine->Stats.DeliveryDeferred++;
}

// Takes a completion that was delivered or dropped off the done list and gives
// its record back.
static void
__RemoveCompletionLocked(
    _In_ NetOpEngine_t*         engine,
    _In_ NetOpEndpointRecord_t* endpoint,
    _In_ uint32_t               index)
{
    NetIndexListRemove(&engine->DoneList, engine->QueueLinks, index);
    endpoint->DoneCount--;
    engine->Deliverable--;
    NetOpFreeLocked(engine, index);
}

// Delivers the first completion that can be delivered, or drops it if its
// endpoint is closing. Returns false if there was none.
static bool
__RunDeliver(
    _In_ NetOpEngine_t* engine)
{
    NetOpCompletion_t      completion;
    NetOpEndpointRecord_t* endpoint;
    uint32_t               index;
    bool                   closing;
    oserr_t                status = OS_EOK;

    NetOpLock(engine);
    index = __FirstDeliverableLocked(engine);
    if (index == NET_SLOT_NONE) {
        NetOpUnlock(engine);
        return false;
    }

    endpoint = &engine->Endpoints[engine->Ops[index].EndpointIndex];
    closing = NetOpEndpointIsClosing(endpoint);
    endpoint->ResumeRequested = false;
    completion = (NetOpCompletion_t) {
        .EndpointKey = endpoint->Key,
        .Client = engine->Clients[endpoint->ClientIndex].Id,
        .RequestId = engine->Ops[index].Request.RequestId,
        .Type = engine->Ops[index].Request.Type,
        .Status = engine->Ops[index].Status,
        .Transferred = engine->Ops[index].Transferred
    };
    NetOpUnlock(engine);

    // The record stays in the done list while the hook runs, so the endpoint
    // cannot finish and nothing else can take the record. Nobody waits for the
    // completions of a closing endpoint, so Deliver is not called for them.
    if (!closing) {
        status = engine->Config.Hooks.Deliver(engine->Config.Hooks.Context, &completion);
    }

    NetOpLock(engine);
    if (status == OS_EBUSY) {
        __DeferDeliveryLocked(engine, endpoint);
        NetOpUnlock(engine);
        return true;
    }

    if (status != OS_EOK) {
        // Any other error means the consumer is gone.
        WARNING("NET-OP: delivering the result of request %llu failed: %u, result dropped",
                (unsigned long long)completion.RequestId, status);
    }

    if (closing || status != OS_EOK) {
        engine->Stats.DeliveryDropped++;
    } else {
        engine->Stats.Delivered++;
    }
    __RemoveCompletionLocked(engine, endpoint, index);
    NetOpUnlock(engine);
    return true;
}

// Starts the first queued operation, if there is one. It is the last pass, so
// nothing depends on whether it found work.
static void
__RunDispatch(
    _In_ NetOpEngine_t* engine,
    _In_ uint64_t       now)
{
    NetOperation_t operation;
    NetOpStart_t   handler;
    NetOpRecord_t* op;
    uint32_t       transferred = 0;
    uint32_t       index;
    oserr_t        status;

    NetOpLock(engine);
    index = engine->DispatchList.Head;
    if (index == NET_SLOT_NONE) {
        NetOpUnlock(engine);
        return;
    }

    op = &engine->Ops[index];
    NetIndexListRemove(&engine->DispatchList, engine->QueueLinks, index);
    op->State = NET_OP_STARTING;
    engine->Stats.Dispatched++;
    __SnapshotLocked(engine, index, &operation);
    handler = engine->Handlers[operation.Request.Type].Start;
    NetOpUnlock(engine);

    status = handler(engine->Config.Hooks.Context, now, &operation, &transferred);

    // A STARTING operation is only moved on here, so it is still STARTING.
    NetOpLock(engine);
    if (status == OS_EINPROGRESS) {
        // Dispatched, but not ended. A cancel that came in meanwhile is
        // listed now, so the cancel pass calls the Cancel handler.
        op->State = NET_OP_PENDING;
        if (op->CancelState == NET_OP_CANCEL_REQUESTED) {
            NetOpCancelListAddLocked(engine, index);
            op->CancelState = NET_OP_CANCEL_LISTED;
        }
    } else {
        NetOpCompleteLocked(engine, index, status, status == OS_EOK ? transferred : 0);
    }
    NetOpUnlock(engine);
}

/**
 * The work source.
 */

// Tells if one of the passes has something to do. The time is not used,
// since operation work never waits for a time.
static bool
__OpHasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetOpEngine_t* engine = context;
    bool           work;

    NetOpLock(engine);
    work = !NetIndexListIsEmpty(&engine->ClosingList) || !NetIndexListIsEmpty(&engine->CancelList) ||
           engine->Deliverable != 0 || !NetIndexListIsEmpty(&engine->DispatchList);
    NetOpUnlock(engine);
    return work;
}

// Does one step of work. The passes are tried in order until one finds work.
// Close and cancel come first, so they progress however much is queued, then
// delivery, then the start of a queued operation. The handlers get the time of
// the work item, since a protocol module never reads a clock itself.
static void
__OpRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetOpEngine_t* engine = context;

    if (__RunClosing(engine) || __RunCancel(engine, now) || __RunDeliver(engine)) {
        return;
    }
    __RunDispatch(engine, now);
}

void
NetOpGetWorkSource(
    _In_  NetOpEngine_t*        engine,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    *sourceOut = (NetSchedulerSource_t) {
        .Context = engine,
        .HasWork = __OpHasWork,
        .RunOne = __OpRunOne
    };
}
