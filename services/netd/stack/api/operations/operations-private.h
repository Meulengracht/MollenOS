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
 * Private records and functions of the socket operation engine, shared by its
 * source files:
 *
 *   engine.c     the engine itself: its lock, creating and destroying it,
 *                adding it to the stack as a module, the handlers, quiescing
 *                and the statistics
 *   operation.c  the operations: limits, lists, submit, cancel, complete and
 *                freeing a record
 *   endpoint.c   endpoints and clients, and resuming delivery
 *   passes.c     the passes the stack worker runs
 *
 * Code outside the engine must use operation.h and never include this file.
 *
 * All state is protected by one mutex. Critical sections only move records
 * between lists and change counters, so they are short and bounded. Handlers
 * and hooks always run outside the lock. Every list links records by index
 * through a link array that is allocated with the engine (see
 * util/indexlist.h), and every record is in each list at most once, so linking
 * never needs memory and never fails. That is what keeps cancel and close
 * possible when ordinary submissions are refused.
 *
 * An operation record is in these lists:
 *   endpoint list   from accept until the record is freed.
 *   dispatch list   while QUEUED.
 *   done list       while DONE, until delivered or dropped.
 *   cancel list     while a cancel waits for the worker to run its handler.
 *
 * An endpoint record is in the closing list while it waits for the closing
 * pass. NetOpCancelState and NetOpEndpointState below name the steps of a
 * cancel and of the life of an endpoint. The list helpers only change lists.
 * The caller changes the state that goes with the list in the same place.
 *
 * A function whose name ends in Locked must be called with the engine lock
 * held. The other functions take or give up the lock themselves.
 */

#ifndef __NETD_OPERATIONS_OPERATIONS_PRIVATE_H__
#define __NETD_OPERATIONS_OPERATIONS_PRIVATE_H__

#include "operation.h"
#include "../../base/util/indexlist.h"
#include <stdatomic.h>
#include <threads.h>

// What is charged against a limit. The engine, every client and every endpoint
// have one. Operations counts the operation records that are taken, so it only
// goes down when a record is freed. Bytes and Descriptors are the charges of
// the operations that have not ended, and are given back when an operation
// ends.
typedef struct NetOpUsage {
    uint32_t Operations;
    uint64_t Bytes;
    uint32_t Descriptors;
} NetOpUsage_t;

// Whether the engine takes new endpoints and operations. NetOpQuiesce moves an
// engine to QUIESCING, and it never goes back.
enum NetOpEngineState {
    // Endpoints can be opened and operations submitted.
    NET_OP_ENGINE_ACCEPTING = 0,
    // NetOpQuiesce was called. Open and Submit are refused, and the endpoints
    // that were left are closed.
    NET_OP_ENGINE_QUIESCING
};

// How far the cancellation of one operation has come. It is separate from the
// state of the operation, because a cancel can be asked for in every state
// before DONE.
enum NetOpCancelState {
    // Nobody has asked to cancel the operation.
    NET_OP_CANCEL_NONE = 0,
    // A cancel was asked for, and the operation is not on the cancel list.
    // Either its Start handler is still running, and the worker lists it when
    // Start returns OS_EINPROGRESS, or the operation ended before the Cancel
    // handler was called.
    NET_OP_CANCEL_REQUESTED,
    // The operation is PENDING and on the cancel list. It waits for the worker
    // to call the Cancel handler.
    NET_OP_CANCEL_LISTED,
    // The worker took the operation off the cancel list to call the Cancel
    // handler. The next terminal result reports OS_ECANCELLED.
    NET_OP_CANCEL_STARTED
};

// The life of one endpoint record. It goes from FREE to OPEN to CLOSING. From
// there it moves between CLOSING and DRAINING until no operation is left, and
// then back to FREE.
enum NetOpEndpointState {
    // The record is not in use. It is on the free list, unless it ran out of
    // generations and was retired.
    NET_OP_ENDPOINT_FREE = 0,
    // The endpoint accepts operations.
    NET_OP_ENDPOINT_OPEN,
    // The endpoint was closed and is on the closing list. It waits for the
    // closing pass, which cancels its operations and frees the record if no
    // operation is left.
    NET_OP_ENDPOINT_CLOSING,
    // The closing pass has run and operations are still left. The endpoint is
    // off the closing list. The last record that is freed lists it again.
    NET_OP_ENDPOINT_DRAINING
};

// One operation. EndpointIndex is the index of its endpoint record. The two
// Charged fields are what the operation is charged, and both are zero once it
// is DONE. Status and Transferred hold the terminal result.
typedef struct NetOpRecord {
    enum NetOpState       State;
    uint64_t              Generation;
    uint32_t              EndpointIndex;
    NetOpRequest_t        Request;
    uint64_t              ChargedBytes;
    uint32_t              ChargedDescriptors;
    enum NetOpCancelState CancelState;
    oserr_t               Status;
    uint32_t              Transferred;
    uint32_t              NextFree;
} NetOpRecord_t;

// The life of one client record. It is taken for the first endpoint of a
// client and freed with the last one.
enum NetOpClientState {
    // The record belongs to no client.
    NET_OP_CLIENT_FREE = 0,
    // The record belongs to the client in Id, which has at least one endpoint
    // record that is not freed.
    NET_OP_CLIENT_IN_USE
};

// One client that has endpoints. Id is the value given to NetOpEndpointOpen.
// Endpoints counts the endpoint records of the client, closing ones included.
// Usage is what the operations of all of them are charged.
typedef struct NetOpClientRecord {
    enum NetOpClientState State;
    uint64_t              Id;
    uint32_t              Endpoints;
    NetOpUsage_t          Usage;
} NetOpClientRecord_t;

// One endpoint. ClientIndex is the index of its client record.
typedef struct NetOpEndpointRecord {
    enum NetOpEndpointState State;
    uint64_t                Generation;
    uint64_t                Key;
    uint32_t                ClientIndex;
    // The consumer reported it was full, so the completions of this endpoint
    // are held back until NetOpDeliverResume. It can be set and cleared many
    // times while the endpoint is OPEN, and is never set on an endpoint that
    // is closing or draining.
    bool                    Blocked;
    // NetOpDeliverResume was called since the last delivery attempt began.
    // The delivery pass clears it before it calls Deliver, so a resume that
    // comes while the hook runs is still seen when the hook returns OS_EBUSY.
    bool                    ResumeRequested;
    // The operations of the endpoint, newest first. See EndpointLinks.
    NetIndexList_t          Ops;
    uint32_t                OpCount;
    uint32_t                DoneCount;
    NetOpUsage_t            Usage;
    uint32_t                NextFree;
} NetOpEndpointRecord_t;

typedef struct NetOpHandlerSet {
    NetOpStart_t  Start;
    NetOpCancel_t Cancel;
} NetOpHandlerSet_t;

struct NetOpEngine {
    NetOpConfig_t         Config;
    mtx_t                 Lock;
    enum NetOpEngineState State;
    atomic_uint           ActiveWakes;

    NetOpRecord_t*         Ops;
    NetSlotFreeList_t      FreeOps;
    NetOpEndpointRecord_t* Endpoints;
    NetSlotFreeList_t      FreeEndpoints;
    NetOpClientRecord_t*   Clients;

    // What the engine holds right now. EndpointCount is the number of endpoint
    // records that are not FREE, closing ones included. Usage is what all
    // operations together are charged. Both decide if the engine is idle, and
    // NetOpGetStats reports them as the Live fields.
    uint32_t          EndpointCount;
    NetOpUsage_t      Usage;
    NetOpLimits_t     Global;
    NetOpHandlerSet_t Handlers[NET_OP_TYPE_COUNT];

    // The lists of operation records (see util/indexlist.h). Each link array
    // has one entry per operation record. DispatchList and DoneList share
    // QueueLinks, because an operation is QUEUED or DONE and never both.
    NetIndexLink_t* QueueLinks;
    NetIndexLink_t* EndpointLinks;
    NetIndexLink_t* CancelLinks;
    // Operations that wait for the worker to start them, oldest first.
    NetIndexList_t  DispatchList;
    // Operations that ended and wait for delivery, oldest first.
    NetIndexList_t  DoneList;
    // PENDING operations whose Cancel handler the worker must call.
    NetIndexList_t  CancelList;
    // Completions that can be delivered now: those of endpoints that are not
    // held back, and those of closing endpoints, which are dropped.
    uint32_t        Deliverable;

    // Endpoints that wait for the closing pass, oldest first. ClosingLinks
    // has one entry per endpoint record.
    NetIndexLink_t* ClosingLinks;
    NetIndexList_t  ClosingList;

    // Counters of what has happened. The Live fields are not kept here.
    // NetOpGetStats fills them in from EndpointCount and Usage.
    NetOpStats_t    Stats;
};

/**
 * The lock, implemented in engine.c.
 */

/**
 * @brief Takes the engine lock. It does not return an error. On Vali
 * mtx_lock cannot fail (librt/libc/include/threads.h), and the registry lock
 * in adapters/ is taken with usched_mtx_lock, which returns nothing. If the
 * lock fails all the same, the failure is logged and the process stops,
 * because the engine cannot be used without its lock.
 */
void
NetOpLock(
    _In_ NetOpEngine_t* engine);

/**
 * @brief Gives up the lock without waking the worker. Used when the caller
 * left no new work for the worker, for example after a refused call.
 */
void
NetOpUnlock(
    _In_ NetOpEngine_t* engine);

/**
 * @brief Gives up the lock and then calls the Wake hook, so the worker looks
 * at the engine. Used when the caller left new work for the worker: an
 * accepted or cancelled operation, a result, a closed endpoint or a resumed
 * delivery. The hook runs outside the lock. An engine without a Wake hook is
 * only unlocked.
 */
void
NetOpUnlockAndWake(
    _In_ NetOpEngine_t* engine);

/**
 * Lists and the end of an operation, implemented in operation.c.
 */

/**
 * @brief Puts a PENDING operation on the cancel list. The caller sets its
 * CancelState to NET_OP_CANCEL_LISTED.
 */
void
NetOpCancelListAddLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index);

/**
 * @brief Takes an operation off the cancel list. The caller sets its new
 * CancelState.
 */
void
NetOpCancelListRemoveLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index);

/**
 * @brief Tells if an endpoint was closed and its record is not freed yet.
 */
static inline bool
NetOpEndpointIsClosing(
    _In_ const NetOpEndpointRecord_t* endpoint)
{
    return endpoint->State == NET_OP_ENDPOINT_CLOSING || endpoint->State == NET_OP_ENDPOINT_DRAINING;
}

/**
 * @brief Puts an endpoint at the end of the closing list. It must not be on
 * the list. The caller sets its State to NET_OP_ENDPOINT_CLOSING.
 */
void
NetOpClosingListAddLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index);

/**
 * @brief Takes the first endpoint off the closing list. The list must not be
 * empty.
 *
 * @return The index of the endpoint record.
 */
uint32_t
NetOpClosingListPopLocked(
    _In_ NetOpEngine_t* engine);

/**
 * @brief Records the terminal result of an operation that has not ended, gives
 * its byte and descriptor charges back and queues the result for delivery. The
 * record itself stays charged until NetOpFreeLocked, since the result still
 * uses it. It cannot fail.
 */
void
NetOpCompleteLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index,
    _In_ oserr_t        status,
    _In_ uint32_t       transferred);

/**
 * @brief Asks for the cancel of an operation. A queued operation ends at once
 * with OS_ECANCELLED. A pending one goes on the cancel list, and the worker
 * calls its Cancel handler. For an operation whose Start handler is running,
 * the cancel is only recorded, and the worker lists it when Start returns
 * OS_EINPROGRESS. An operation that has ended, or whose cancel was asked for
 * already, is left as it is.
 */
void
NetOpRequestCancelLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index);

/**
 * @brief Gives a delivered or dropped operation record back. If that was the
 * last record of a draining endpoint, the endpoint goes back on the closing
 * list, so the closing pass can free it.
 */
void
NetOpFreeLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index);

/**
 * Endpoints, implemented in endpoint.c.
 */

/**
 * @brief Takes the lock and resolves an endpoint reference to the index of its
 * record. The lock is held when the function returns, whatever the result, so
 * the caller gives it up on every path.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a reference that cannot name a record,
 *         or OS_ENOENT for a stale one.
 */
oserr_t
NetOpLockAndResolveEndpoint(
    _In_  NetOpEngine_t*            engine,
    _In_  const NetOpEndpointRef_t* ref,
    _Out_ uint32_t*                 indexOut);

/**
 * @brief Stops new operations for an open endpoint and lists it for the
 * closing pass. A closing endpoint drops its completions, so it is never held
 * back.
 */
void
NetOpCloseEndpointLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index);

/**
 * @brief Frees the record of a closed endpoint that has no operation left, and
 * the record of its client if this was the last endpoint of the client. The
 * caller calls the Released hook afterwards, outside the lock.
 */
void
NetOpReleaseEndpointLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index);

#ifdef NET_CORE_TEST_HOOKS
/**
 * Hook of the host tests. NetOpTestFailAllocation makes one allocation of
 * NetOpEngineCreate fail (engine.c).
 */
extern uint32_t NetOpTestFailAllocation;
#endif

#endif //!__NETD_OPERATIONS_OPERATIONS_PRIVATE_H__
