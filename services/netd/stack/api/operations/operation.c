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
 * The operations of the socket operation engine: the limits they are charged
 * against, the lists they are on, and submitting, cancelling, completing and
 * freeing them.
 */

#include "operations-private.h"
#include <ddk/utils.h>

/**
 * Usage and limits.
 */

// Tells if an amount of bytes and descriptors, and one more operation record,
// fit under a limit next to what is charged already. A zero limit field means
// no limit.
static bool
__Fits(
    _In_ const NetOpUsage_t*  usage,
    _In_ const NetOpLimits_t* limits,
    _In_ uint64_t             bytes,
    _In_ uint32_t             descriptors)
{
    if (limits->Operations != 0 && usage->Operations >= limits->Operations) {
        return false;
    }
    if (limits->Bytes != 0 && (usage->Bytes > limits->Bytes || bytes > limits->Bytes - usage->Bytes)) {
        return false;
    }
    if (limits->Descriptors != 0 &&
        (usage->Descriptors > limits->Descriptors || descriptors > limits->Descriptors - usage->Descriptors)) {
        return false;
    }
    return true;
}

// Every amount is charged at three levels: the engine, the client and the
// endpoint. An accepted operation adds its record, its bytes and its
// descriptors. They are given back in two steps. The bytes and descriptors go
// when the operation ends, and the record goes when it is freed, because a
// result that waits for delivery still uses a record.
static void
__UsageAdd(
    _InOut_ NetOpUsage_t*       usage,
    _In_    const NetOpUsage_t* amount)
{
    usage->Operations += amount->Operations;
    usage->Bytes += amount->Bytes;
    usage->Descriptors += amount->Descriptors;
}

// Gives an amount back that __UsageAdd charged before.
static void
__UsageSubtract(
    _InOut_ NetOpUsage_t*       usage,
    _In_    const NetOpUsage_t* amount)
{
    usage->Operations -= amount->Operations;
    usage->Bytes -= amount->Bytes;
    usage->Descriptors -= amount->Descriptors;
}

/**
 * Operation lists. The lists themselves are in util/indexlist.h. The helpers
 * here keep the counters that belong to a list in step with it.
 */

// Links an operation into the list of its endpoint, where it stays until its
// record is freed.
static void
__EndpointListAddLocked(
    _In_ NetOpEngine_t*         engine,
    _In_ NetOpEndpointRecord_t* endpoint,
    _In_ uint32_t               index)
{
    NetIndexListPrepend(&endpoint->Ops, engine->EndpointLinks, index);
    endpoint->OpCount++;
}

static void
__EndpointListRemoveLocked(
    _In_ NetOpEngine_t*         engine,
    _In_ NetOpEndpointRecord_t* endpoint,
    _In_ uint32_t               index)
{
    NetIndexListRemove(&endpoint->Ops, engine->EndpointLinks, index);
    endpoint->OpCount--;
}

// Finds the operation of an endpoint that carries a request ID. Submit refuses
// an ID that is in use, so at most one record matches. Returns NET_SLOT_NONE if
// there is none.
static uint32_t
__FindRequestLocked(
    _In_ const NetOpEngine_t*         engine,
    _In_ const NetOpEndpointRecord_t* endpoint,
    _In_ uint64_t                     requestId)
{
    uint32_t i;

    for (i = endpoint->Ops.Head; i != NET_SLOT_NONE; i = engine->EndpointLinks[i].Next) {
        if (engine->Ops[i].Request.RequestId == requestId) {
            return i;
        }
    }
    return NET_SLOT_NONE;
}

void
NetOpCancelListAddLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index)
{
    NetIndexListPrepend(&engine->CancelList, engine->CancelLinks, index);
}

void
NetOpCancelListRemoveLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index)
{
    NetIndexListRemove(&engine->CancelList, engine->CancelLinks, index);
}

void
NetOpClosingListAddLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index)
{
    NetIndexListAppend(&engine->ClosingList, engine->ClosingLinks, index);
}

uint32_t
NetOpClosingListPopLocked(
    _In_ NetOpEngine_t* engine)
{
    uint32_t index = engine->ClosingList.Head;

    NetIndexListRemove(&engine->ClosingList, engine->ClosingLinks, index);
    return index;
}

/**
 * Ending operations.
 */

void
NetOpCompleteLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index,
    _In_ oserr_t        status,
    _In_ uint32_t       transferred)
{
    NetOpRecord_t*         op = &engine->Ops[index];
    NetOpEndpointRecord_t* endpoint = &engine->Endpoints[op->EndpointIndex];
    NetOpClientRecord_t*   client = &engine->Clients[endpoint->ClientIndex];
    NetOpUsage_t           charges = { .Bytes = op->ChargedBytes, .Descriptors = op->ChargedDescriptors };

    if (op->State == NET_OP_QUEUED) {
        NetIndexListRemove(&engine->DispatchList, engine->QueueLinks, index);
    }

    // An operation that ends while it waits for its Cancel handler leaves the
    // cancel list. The handler is then never called.
    if (op->CancelState == NET_OP_CANCEL_LISTED) {
        NetOpCancelListRemoveLocked(engine, index);
        op->CancelState = NET_OP_CANCEL_REQUESTED;
    }

    __UsageSubtract(&engine->Usage, &charges);
    __UsageSubtract(&client->Usage, &charges);
    __UsageSubtract(&endpoint->Usage, &charges);
    op->ChargedBytes = 0;
    op->ChargedDescriptors = 0;

    op->Status = status;
    op->Transferred = transferred;
    op->State = NET_OP_DONE;
    NetIndexListAppend(&engine->DoneList, engine->QueueLinks, index);
    endpoint->DoneCount++;
    if (!endpoint->Blocked) {
        engine->Deliverable++;
    }

    engine->Stats.Completed++;
    if (status == OS_ECANCELLED) {
        engine->Stats.Cancelled++;
    }
}

void
NetOpRequestCancelLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index)
{
    NetOpRecord_t* op = &engine->Ops[index];

    if (op->State == NET_OP_DONE || op->CancelState != NET_OP_CANCEL_NONE) {
        return;
    }

    if (op->State == NET_OP_QUEUED) {
        op->CancelState = NET_OP_CANCEL_REQUESTED;
        NetOpCompleteLocked(engine, index, OS_ECANCELLED, 0);
    } else if (op->State == NET_OP_PENDING) {
        NetOpCancelListAddLocked(engine, index);
        op->CancelState = NET_OP_CANCEL_LISTED;
    } else {
        // STARTING. The dispatch pass lists the operation when Start returns.
        op->CancelState = NET_OP_CANCEL_REQUESTED;
    }
}

void
NetOpFreeLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index)
{
    NetOpRecord_t*         op = &engine->Ops[index];
    uint32_t               endpointIndex = op->EndpointIndex;
    NetOpEndpointRecord_t* endpoint = &engine->Endpoints[endpointIndex];
    NetOpClientRecord_t*   client = &engine->Clients[endpoint->ClientIndex];
    NetOpUsage_t           record = { .Operations = 1 };

    // The bytes and descriptors went back when the operation ended. The record
    // itself is all that is left to give back.
    __EndpointListRemoveLocked(engine, endpoint, index);
    __UsageSubtract(&engine->Usage, &record);
    __UsageSubtract(&client->Usage, &record);
    __UsageSubtract(&endpoint->Usage, &record);

    // The new generation makes every reference to the old operation stale. A
    // record that ran out of generations stays FREE and off the free list, so
    // it is never handed out again.
    op->State = NET_OP_FREE;
    op->CancelState = NET_OP_CANCEL_NONE;
    if (!NetSlotFreeListRelease(&engine->FreeOps, index, &op->Generation)) {
        WARNING("NET-OP: operation record %u is retired, the engine holds one operation less from now on", index);
    }

    // A draining endpoint waits for its last record. It goes back on the
    // closing list, and the closing pass frees it. An endpoint that is still
    // CLOSING is on the list already.
    if (endpoint->State == NET_OP_ENDPOINT_DRAINING && endpoint->OpCount == 0) {
        NetOpClosingListAddLocked(engine, endpointIndex);
        endpoint->State = NET_OP_ENDPOINT_CLOSING;
    }
}

/**
 * Submit, cancel, complete.
 */

// Checks the fields of a request and gives the number of bytes it is charged.
static oserr_t
__ValidateRequestLocked(
    _In_  const NetOpEngine_t*  engine,
    _In_  const NetOpRequest_t* request,
    _Out_ uint64_t*             bytesOut)
{
    if (request == NULL || request->Type <= NET_OP_NONE || request->Type >= NET_OP_TYPE_COUNT) {
        return OS_EINVALPARAMS;
    }
    *bytesOut = 0;
    if (request->Type == NET_OP_SEND || request->Type == NET_OP_RECEIVE) {
        uint32_t length = request->Type == NET_OP_SEND ? request->Data.Send.Length
                                                       : request->Data.Receive.Length;
        if (length == 0) {
            return OS_EINVALPARAMS;
        }
        *bytesOut = length;
    }
    if (request->Type == NET_OP_CONNECT && request->Data.Connect.Address.Family == NET_FAMILY_NONE) {
        return OS_EINVALPARAMS;
    }
    if (request->Type == NET_OP_BIND && request->Data.Bind.Address.Family == NET_FAMILY_NONE) {
        return OS_EINVALPARAMS;
    }
    if (engine->Handlers[request->Type].Start == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Decides if a valid request can be accepted on an endpoint right now: the
// endpoint must be open, the request ID must be free, and there must be room
// under every limit. A request that is turned away for room is counted as
// refused. Whether a record is free is checked when it is taken.
static oserr_t
__CheckCanAcceptLocked(
    _In_ NetOpEngine_t*        engine,
    _In_ uint32_t              endpointIndex,
    _In_ const NetOpRequest_t* request,
    _In_ uint64_t              bytes)
{
    const NetOpEndpointRecord_t* endpoint = &engine->Endpoints[endpointIndex];
    const NetOpClientRecord_t*   client = &engine->Clients[endpoint->ClientIndex];

    if (engine->State == NET_OP_ENGINE_QUIESCING || NetOpEndpointIsClosing(endpoint)) {
        return OS_ENOTCONNECTED;
    }
    // The ID stays in use until the record is freed, so that a cancel always
    // names one operation.
    if (__FindRequestLocked(engine, endpoint, request->RequestId) != NET_SLOT_NONE) {
        return OS_EINVALPARAMS;
    }
    if (!__Fits(&engine->Usage, &engine->Global, bytes, request->Descriptors) ||
        !__Fits(&client->Usage, &engine->Config.PerClient, bytes, request->Descriptors) ||
        !__Fits(&endpoint->Usage, &engine->Config.PerEndpoint, bytes, request->Descriptors)) {
        engine->Stats.Refused++;
        return OS_EBUSY;
    }
    return OS_EOK;
}

// Fills the record that was taken for a request that passed
// __CheckCanAcceptLocked, charges the request to the engine, the client and
// the endpoint, and queues the operation for the worker. It cannot fail.
static void
__AcceptLocked(
    _In_  NetOpEngine_t*        engine,
    _In_  uint32_t              index,
    _In_  uint32_t              endpointIndex,
    _In_  const NetOpRequest_t* request,
    _In_  uint64_t              bytes,
    _Out_ NetOpRef_t*           refOut)
{
    NetOpEndpointRecord_t* endpoint = &engine->Endpoints[endpointIndex];
    NetOpClientRecord_t*   client = &engine->Clients[endpoint->ClientIndex];
    NetOpUsage_t           charge = { .Operations = 1, .Bytes = bytes, .Descriptors = request->Descriptors };
    NetOpRecord_t*         op = &engine->Ops[index];

    op->State = NET_OP_QUEUED;
    op->EndpointIndex = endpointIndex;
    op->Request = *request;
    op->ChargedBytes = bytes;
    op->ChargedDescriptors = request->Descriptors;
    op->CancelState = NET_OP_CANCEL_NONE;
    op->Status = OS_EOK;
    op->Transferred = 0;

    __EndpointListAddLocked(engine, endpoint, index);
    __UsageAdd(&engine->Usage, &charge);
    __UsageAdd(&client->Usage, &charge);
    __UsageAdd(&endpoint->Usage, &charge);
    NetIndexListAppend(&engine->DispatchList, engine->QueueLinks, index);

    engine->Stats.Accepted++;

    refOut->Slot = index;
    refOut->Generation = op->Generation;
}

oserr_t
NetOpSubmit(
    _In_  NetOpEngine_t*            engine,
    _In_  const NetOpEndpointRef_t* endpointRef,
    _In_  const NetOpRequest_t*     request,
    _Out_ NetOpRef_t*               refOut)
{
    uint64_t bytes;
    uint32_t endpointIndex;
    uint32_t index;
    oserr_t  oserr;

    if (engine == NULL || refOut == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = NetOpLockAndResolveEndpoint(engine, endpointRef, &endpointIndex);
    if (oserr != OS_EOK) {
        goto unlock;
    }
    oserr = __ValidateRequestLocked(engine, request, &bytes);
    if (oserr != OS_EOK) {
        goto unlock;
    }
    oserr = __CheckCanAcceptLocked(engine, endpointIndex, request, bytes);
    if (oserr != OS_EOK) {
        goto unlock;
    }
    if (!NetSlotFreeListTake(&engine->FreeOps, &index)) {
        engine->Stats.Refused++;
        oserr = OS_EBUSY;
        goto unlock;
    }

    __AcceptLocked(engine, index, endpointIndex, request, bytes, refOut);
    NetOpUnlockAndWake(engine);
    return OS_EOK;

unlock:
    NetOpUnlock(engine);
    return oserr;
}

oserr_t
NetOpCancel(
    _In_ NetOpEngine_t*            engine,
    _In_ const NetOpEndpointRef_t* endpointRef,
    _In_ uint64_t                  requestId)
{
    uint32_t endpointIndex;
    uint32_t index;
    oserr_t  oserr;

    if (engine == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = NetOpLockAndResolveEndpoint(engine, endpointRef, &endpointIndex);
    if (oserr != OS_EOK) {
        goto unlock;
    }
    // An operation that has ended keeps its result, so it is not live here.
    index = __FindRequestLocked(engine, &engine->Endpoints[endpointIndex], requestId);
    if (index == NET_SLOT_NONE || engine->Ops[index].State == NET_OP_DONE) {
        oserr = OS_ENOENT;
        goto unlock;
    }

    NetOpRequestCancelLocked(engine, index);
    NetOpUnlockAndWake(engine);
    return OS_EOK;

unlock:
    NetOpUnlock(engine);
    return oserr;
}

// Takes the lock and resolves an operation reference to the index of its
// record. The lock is held when the function returns, whatever the result.
// Returns OS_EOK, OS_EINVALPARAMS for a reference that cannot name a record,
// or OS_ENOENT for a stale one.
static oserr_t
__LockAndResolveOp(
    _In_  NetOpEngine_t*    engine,
    _In_  const NetOpRef_t* ref,
    _Out_ uint32_t*         indexOut)
{
    NetOpLock(engine);
    if (ref == NULL || !NetSlotIsInRange(ref->Slot, ref->Generation, engine->Config.MaxOperations)) {
        return OS_EINVALPARAMS;
    }
    if (engine->Ops[ref->Slot].Generation != ref->Generation ||
        engine->Ops[ref->Slot].State == NET_OP_FREE) {
        return OS_ENOENT;
    }
    *indexOut = ref->Slot;
    return OS_EOK;
}

oserr_t
NetOpComplete(
    _In_ NetOpEngine_t*    engine,
    _In_ const NetOpRef_t* ref,
    _In_ oserr_t           status,
    _In_ uint32_t          transferred)
{
    NetOpRecord_t* op;
    uint32_t       index;
    oserr_t        oserr;

    if (engine == NULL || status == OS_EINPROGRESS) {
        return OS_EINVALPARAMS;
    }

    oserr = __LockAndResolveOp(engine, ref, &index);
    if (oserr != OS_EOK) {
        // The record was freed, so the operation ended and was delivered
        // before this result came. A reference that never named a record is a
        // bad parameter and is not counted.
        if (oserr == OS_ENOENT) {
            engine->Stats.StaleResults++;
        }
        goto unlock;
    }
    op = &engine->Ops[index];
    if (op->State == NET_OP_DONE) {
        // The operation ended before, for example through a cancel, and its
        // result still waits for delivery. The first result is kept.
        engine->Stats.StaleResults++;
        oserr = OS_ENOENT;
        goto unlock;
    }
    if (op->State != NET_OP_PENDING) {
        // Only the return value of Start ends an operation that is queued or
        // still starting.
        WARNING("NET-OP: result for operation %u that is not pending (state %u)", index, op->State);
        oserr = OS_EINVALPARAMS;
        goto unlock;
    }

    // Once the Cancel handler was called the operation reports cancellation,
    // whatever result the protocol gives. The byte count is kept.
    if (op->CancelState == NET_OP_CANCEL_STARTED) {
        status = OS_ECANCELLED;
    }
    NetOpCompleteLocked(engine, index, status, transferred);
    NetOpUnlockAndWake(engine);
    return OS_EOK;

unlock:
    NetOpUnlock(engine);
    return oserr;
}

oserr_t
NetOpGetState(
    _In_  NetOpEngine_t*    engine,
    _In_  const NetOpRef_t* ref,
    _Out_ enum NetOpState*  stateOut)
{
    uint32_t index;
    oserr_t  oserr;

    if (engine == NULL || stateOut == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = __LockAndResolveOp(engine, ref, &index);
    if (oserr != OS_EOK) {
        goto unlock;
    }
    *stateOut = engine->Ops[index].State;

unlock:
    NetOpUnlock(engine);
    return oserr;
}
