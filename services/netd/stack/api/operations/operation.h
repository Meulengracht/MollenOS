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
 * NetProtocolsAdd adds the engine to the stack (runtime/protocols.c) and the
 * Internet socket layer (inet/inet-module.h) configures its hooks and bind and
 * connect handlers on it.
 *
 * Socket operations: bind, connect, accept, send and receive that end later
 * than the call that started them. The engine keeps what such an operation needs
 * for its whole life. docs/packet-core-design.md ("Socket operations") gives
 * the reasons for its design.
 *
 * An endpoint is the object operations run on, usually one socket. Opening an
 * endpoint registers it with a client (the process group that owns the socket)
 * and an opaque key. The engine never reads the object behind the key. The
 * caller must keep that object alive from before NetOpEndpointOpen until the
 * Released hook runs for the endpoint. Released runs only after the endpoint
 * is closed, every one of its operations has ended and each completion was
 * delivered or dropped.
 *
 * Lifecycle of one operation:
 *   QUEUED    Accepted by NetOpSubmit on any thread. Nothing has run yet.
 *   STARTING  The worker is running the Start handler of its type.
 *   PENDING   Start returned OS_EINPROGRESS. The operation is dispatched, but it
 *             has not ended. The protocol ends it with NetOpComplete.
 *   DONE      The terminal result is recorded. Byte and descriptor charges are
 *             already given back. The result waits for delivery.
 *
 * Start returning OS_EOK or an error ends the operation at once. Start
 * returning OS_EINPROGRESS does not.
 *
 * The record taken when an operation is accepted also holds its result, so
 * ending an operation never needs memory and cannot fail. Completions are
 * delivered in order through the Deliver hook. A consumer without room holds
 * back only its own endpoint until NetOpDeliverResume, and its waiting records
 * still count against the limits. The completions of a closed endpoint are
 * dropped.
 *
 * Cancel and close need no free record, so they work while every submission
 * is refused. An operation that was not started ends at once with
 * OS_ECANCELLED. The worker calls Cancel once for a pending operation. If the
 * protocol needs time to finish, the operation and its charges stay until
 * NetOpComplete. Closing an endpoint cancels all of its operations, and
 * closing a client closes all of its endpoints.
 *
 * Limits are checked when an operation is accepted, never when it runs: the
 * whole engine, each client and each endpoint have limits for operations, bytes
 * and descriptors.
 *
 * Threads: Open, Close, Submit, Cancel, ClientClose and DeliverResume may be
 * called from any thread. The handlers, the work source of the engine (see
 * NetOpGetWorkSource) and the hooks run on the stack worker, and a hook is
 * never called while the engine lock is held. NetOpComplete is meant for the
 * worker, but is safe on any thread. docs/threading.md places the engine among
 * the other threads and locks of netd.
 *
 * NetOpAdd adds the engine to a stack as an optional protocol module (see
 * core/module.h). The stack itself does not know the engine.
 */

#ifndef __NETD_OPERATIONS_OPERATION_H__
#define __NETD_OPERATIONS_OPERATION_H__

#include "../../core/module.h"
#include "../../base/types/netaddr.h"
#include "../../base/util/scheduler.h"

enum NetOpType {
    NET_OP_NONE = 0,
    NET_OP_CONNECT,
    NET_OP_ACCEPT,
    NET_OP_SEND,
    NET_OP_RECEIVE,
    // Gives a socket its local address and port. The port table of a
    // transport belongs to the stack worker, so a bind runs there as well.
    NET_OP_BIND,
    NET_OP_TYPE_COUNT
};

enum NetOpState {
    NET_OP_FREE = 0,
    NET_OP_QUEUED,
    NET_OP_STARTING,
    NET_OP_PENDING,
    NET_OP_DONE
};

/**
 * @brief Identifies one endpoint. The generation changes when the slot is
 * reused, so a stale reference never reaches a later endpoint. Zero is invalid.
 */
typedef struct NetOpEndpointRef {
    uint32_t Slot;
    uint64_t Generation;
} NetOpEndpointRef_t;

/**
 * @brief Identifies one operation, with the same rules as an endpoint reference.
 */
typedef struct NetOpRef {
    uint32_t Slot;
    uint64_t Generation;
} NetOpRef_t;

#define NET_OP_REF_INVALID ((NetOpRef_t) { 0, 0 })

static inline bool
NetOpRefIsValid(
    _In_ const NetOpRef_t* ref)
{
    return ref->Generation != 0;
}

/**
 * @brief The typed part of a request. Only the member of the request type is
 * used. Accept has none.
 *
 * NetOpAddress_t is the address and port of a bind or a connect: the local
 * side for a bind, and the peer for a connect. The address must have a
 * family. The engine checks nothing else, and the transport checks the rest,
 * for example the port 0 of a bind that asks for an ephemeral port.
 */
typedef struct NetOpAddress {
    NetAddress_t Address;
    uint16_t     Port;
} NetOpAddress_t;

typedef struct NetOpTransfer {
    uint32_t Length;
} NetOpTransfer_t;

/**
 * @brief A request. RequestId is chosen by the client and names the operation
 * in a cancel, so it must be unique among the live operations of an endpoint.
 * Descriptors is the number of descriptors the operation holds until it ends
 * (see NetOpLimits_t). Send and receive are charged their Length in bytes, and
 * the other types no bytes.
 */
typedef struct NetOpRequest {
    enum NetOpType Type;
    uint64_t       RequestId;
    uint32_t       Descriptors;
    union {
        NetOpAddress_t  Connect;
        NetOpAddress_t  Bind;
        NetOpTransfer_t Send;
        NetOpTransfer_t Receive;
    } Data;
} NetOpRequest_t;

/**
 * @brief What a handler is told about an operation. Ref identifies it for
 * NetOpComplete. EndpointKey and Client are the values given to
 * NetOpEndpointOpen.
 */
typedef struct NetOperation {
    NetOpRef_t     Ref;
    uint64_t       EndpointKey;
    uint64_t       Client;
    NetOpRequest_t Request;
} NetOperation_t;

/**
 * @brief The end of an operation, as it is delivered. Transferred is the number
 * of bytes that moved, which can be less than the length of a send or receive,
 * also for a cancelled operation.
 */
typedef struct NetOpCompletion {
    uint64_t       EndpointKey;
    uint64_t       Client;
    uint64_t       RequestId;
    enum NetOpType Type;
    oserr_t        Status;
    uint32_t       Transferred;
} NetOpCompletion_t;

/**
 * @brief Starts an operation on the worker. It returns OS_EOK if the operation
 * is complete (Transferred says how many bytes moved), OS_EINPROGRESS if it
 * continues, or an error that ends it. It must not block and must not call
 * NetOpComplete for this operation.
 *
 * @param now Time of the work item that starts the operation, in monotonic
 *            nanoseconds.
 */
typedef oserr_t (*NetOpStart_t)(
    _In_  void*                 context,
    _In_  uint64_t              now,
    _In_  const NetOperation_t* operation,
    _Out_ uint32_t*             transferredOut);

/**
 * @brief Asks the protocol to stop a pending operation. Runs once on the worker.
 *
 * Return OS_EOK after releasing the resources and set transferredOut to the
 * byte count. If work still needs to drain, return OS_EINPROGRESS and call
 * NetOpComplete after releasing the resources. NetOpComplete may run before
 * the handler returns. The first terminal result supplies the byte count and
 * the engine delivers OS_ECANCELLED.
 *
 * Other return codes are logged and leave the operation pending because the
 * protocol may still be using its resources.
 *
 * @param now Time of the work item that cancels the operation, in monotonic
 *            nanoseconds.
 */
typedef oserr_t (*NetOpCancel_t)(
    _In_  void*                 context,
    _In_  uint64_t              now,
    _In_  const NetOperation_t* operation,
    _Out_ uint32_t*             transferredOut);

/**
 * @brief A limit of operations, bytes and descriptors. Zero means no limit
 * other than the one of the whole engine.
 *
 * A descriptor is any item, other than bytes, that the caller wants to bound
 * per operation, for example the buffer entries or packet descriptors that a
 * send keeps until it ends. The engine never looks at them. It only adds up
 * the count each request gives in NetOpRequest_t.Descriptors, and checks the
 * sum against this limit for the endpoint, for its client and for the whole
 * engine.
 */
typedef struct NetOpLimits {
    uint32_t Operations;
    uint64_t Bytes;
    uint32_t Descriptors;
} NetOpLimits_t;

/**
 * @brief The functions around the engine, all called on the worker without the
 * engine lock. Context is passed to each of them and to the handlers.
 *
 * Deliver hands over one completion. It returns OS_EOK if the consumer took it,
 * OS_EBUSY if the consumer has no room (the completion stays, the endpoint is
 * held back, and nothing else for it is delivered until NetOpDeliverResume), or
 * another error if the consumer is gone, which drops the completion.
 *
 * Released says that an endpoint is closed and has nothing left, so its object
 * may now be destroyed. It runs exactly once for each opened endpoint. The
 * completions of an endpoint that is being closed are dropped and not given to
 * Deliver.
 *
 * Wake is optional and is called with WakeContext. It runs after other threads
 * added work, so the worker runs again. A failed wake is not an error, the
 * worker also wakes on a timeout.
 */
typedef struct NetOpHooks {
    void*   Context;
    oserr_t (*Deliver)(void* context, const NetOpCompletion_t* completion);
    void    (*Released)(void* context, uint64_t endpointKey);
    void    (*Wake)(void* context);
    void*   WakeContext;
} NetOpHooks_t;

/**
 * @brief Sizes and limits of an engine, allocated once. MaxOperations is the
 * number of operation records and so the most operations that exist or wait for
 * delivery. MaxBytes and MaxDescriptors cap the charges of the whole engine,
 * with zero meaning no cap. PerClient and PerEndpoint cap one client and one
 * endpoint.
 */
typedef struct NetOpConfig {
    uint32_t      MaxOperations;
    uint32_t      MaxEndpoints;
    uint32_t      MaxClients;
    uint64_t      MaxBytes;
    uint32_t      MaxDescriptors;
    NetOpLimits_t PerClient;
    NetOpLimits_t PerEndpoint;
    NetOpHooks_t  Hooks;
} NetOpConfig_t;

typedef struct NetOpStats {
    uint64_t Accepted;
    // Requests that a limit or a full table turned away.
    uint64_t Refused;
    // Operations the worker has started, whether or not they ended there.
    uint64_t Dispatched;
    uint64_t Completed;
    uint64_t Cancelled;
    uint64_t Delivered;
    // Deliveries that had to wait because the consumer was full.
    uint64_t DeliveryDeferred;
    uint64_t DeliveryDropped;
    // NetOpComplete calls for an operation that was gone or not pending.
    uint64_t StaleResults;
    // What the engine holds at the time of the call. LiveOperations counts the
    // operation records in use, including results that wait for delivery.
    // LiveBytes and LiveDescriptors are the charges of the operations that
    // have not ended. LiveEndpoints counts the endpoints that are open or
    // closed and not released yet.
    uint32_t LiveOperations;
    uint64_t LiveBytes;
    uint32_t LiveDescriptors;
    uint32_t LiveEndpoints;
} NetOpStats_t;

typedef struct NetOpEngine NetOpEngine_t;

/**
 * @brief Allocates an engine.
 *
 * Hooks.Deliver and Hooks.Released may both be NULL when creating the engine
 * and set later with NetOpSetHooks before opening the first endpoint. Setting
 * only one of the two is refused.
 *
 * @return OS_EOK, OS_EINVALPARAMS (a zero count, or only one of Deliver and
 *         Released set) or OS_EOOM.
 */
__EXTERN oserr_t
NetOpEngineCreate(
    _In_  const NetOpConfig_t* config,
    _Out_ NetOpEngine_t**      engineOut);

/**
 * @brief Creates an engine and adds it to a stack as a protocol module. The
 * stack then runs its work, takes it through the shutdown and frees it. The
 * Wake hook of the configuration is replaced by WakeWorker of the services.
 * Call it like NetCoreAddModule, before the worker starts or on the worker.
 *
 * @param services  What the stack offers (see NetCoreGetServices).
 * @param config    Sizes, limits and optional hooks, as for NetOpEngineCreate.
 * @param engineOut Receives the engine. The stack frees it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, the error of
 *         NetOpEngineCreate, or the error of AddModule (for example
 *         OS_ENOTCONNECTED while the stack shuts down). Nothing stays
 *         allocated on failure.
 */
__EXTERN oserr_t
NetOpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  const NetOpConfig_t*       config,
    _Out_ NetOpEngine_t**            engineOut);

/**
 * @brief Frees an engine. Call from the worker or after it has stopped, with
 * new producer calls excluded. An engine that was added with NetOpAdd is freed
 * by the stack and must not be freed here.
 *
 * @return OS_EOK, or OS_EBUSY while an endpoint, operation or wake is active.
 */
__EXTERN oserr_t
NetOpEngineDestroy(
    _In_ NetOpEngine_t* engine);

/**
 * @brief Sets the delivery and release hooks of an engine created without them.
 * Preserves the Wake hook set by NetOpEngineCreate or NetOpAdd unless hooks
 * supplies a non-NULL Wake callback. Only allowed before hooks are set and
 * while no endpoint exists.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or missing Deliver or
 *         Released hook, or OS_EBUSY if hooks are already set or an endpoint
 *         exists.
 */
__EXTERN oserr_t
NetOpSetHooks(
    _In_ NetOpEngine_t*      engine,
    _In_ const NetOpHooks_t* hooks);

/**
 * @brief Sets the handlers of an operation type. A type without a Start handler
 * is refused at submit. Cancel can be omitted when a pending operation can be
 * ended without protocol cleanup. Only allowed when no endpoint exists.
 *
 * @return OS_EOK, OS_EINVALPARAMS or OS_EBUSY if an endpoint exists.
 */
__EXTERN oserr_t
NetOpSetHandlers(
    _In_ NetOpEngine_t* engine,
    _In_ enum NetOpType type,
    _In_ NetOpStart_t   start,
    _In_ NetOpCancel_t  cancel);

/**
 * @brief Registers an endpoint. The caller keeps the object behind key alive
 * until Released runs for it.
 *
 * @param client The group that owns the endpoint. Limits per client apply to it.
 * @return OS_EOK, OS_ENOTCONNECTED if the engine is quiescing or has no hooks
 *         configured, or OS_EBUSY if the endpoint or client table is full.
 *         Nothing is registered on failure, and Released does not follow.
 */
__EXTERN oserr_t
NetOpEndpointOpen(
    _In_  NetOpEngine_t*      engine,
    _In_  uint64_t            client,
    _In_  uint64_t            key,
    _Out_ NetOpEndpointRef_t* endpointOut);

/**
 * @brief Closes an endpoint. New operations are refused from now on, every
 * operation of the endpoint is cancelled, and Released runs once the last
 * operation has ended and its completion has been dropped. Closing twice is
 * refused. Needs no free capacity.
 *
 * @return OS_EOK, or OS_ENOENT if the reference is stale or already closed.
 */
__EXTERN oserr_t
NetOpEndpointClose(
    _In_ NetOpEngine_t*            engine,
    _In_ const NetOpEndpointRef_t* endpoint);

/**
 * @brief Closes every endpoint of a client, for a client that has exited.
 * Needs no free capacity.
 *
 * @return The number of endpoints that were closed by this call.
 */
__EXTERN uint32_t
NetOpClientClose(
    _In_ NetOpEngine_t* engine,
    _In_ uint64_t       client);

/**
 * @brief Accepts an operation. The records and charges are taken here, and
 * given back exactly once. The engine records one result per accepted
 * operation and drops the result if its endpoint is closing.
 *
 * @param refOut Receives the identity of the operation.
 * @return OS_EOK, OS_EINVALPARAMS (bad request, or a RequestId that is in use),
 *         OS_ENOENT (stale endpoint), OS_ENOTCONNECTED (endpoint closed or engine
 *         quiescing), OS_ENOTSUPPORTED (no handler for the type), or OS_EBUSY if
 *         a limit or the record table is used up. No completion follows a
 *         failed submit.
 */
__EXTERN oserr_t
NetOpSubmit(
    _In_  NetOpEngine_t*            engine,
    _In_  const NetOpEndpointRef_t* endpoint,
    _In_  const NetOpRequest_t*     request,
    _Out_ NetOpRef_t*               refOut);

/**
 * @brief Requests cancellation of a live operation by request ID. Once the
 * worker starts cancellation, the terminal result reports OS_ECANCELLED. An
 * operation that ends before then keeps its result. Needs no free capacity.
 *
 * @return OS_EOK, or OS_ENOENT if no such operation is live.
 */
__EXTERN oserr_t
NetOpCancel(
    _In_ NetOpEngine_t*            engine,
    _In_ const NetOpEndpointRef_t* endpoint,
    _In_ uint64_t                  requestId);

/**
 * @brief Ends a pending operation with a result. The charges are given back at
 * once and the completion is queued for delivery. If the worker has started
 * cancellation, the completion reports OS_ECANCELLED and preserves transferred.
 *
 * @return OS_EOK, OS_ENOENT if the operation is gone (it was cancelled or
 *         ended before, which is counted as a stale result), or OS_EINVALPARAMS
 *         if it has not been started or is still starting.
 */
__EXTERN oserr_t
NetOpComplete(
    _In_ NetOpEngine_t*    engine,
    _In_ const NetOpRef_t* ref,
    _In_ oserr_t           status,
    _In_ uint32_t          transferred);

/**
 * @brief Signals that a consumer has room for completions. Any thread may call
 * this, including while a delivery attempt is in progress.
 */
__EXTERN void
NetOpDeliverResume(
    _In_ NetOpEngine_t*            engine,
    _In_ const NetOpEndpointRef_t* endpoint);

/**
 * @brief Gives the state of an operation.
 *
 * @return OS_EOK, or OS_ENOENT if the reference is stale.
 */
__EXTERN oserr_t
NetOpGetState(
    _In_  NetOpEngine_t*    engine,
    _In_  const NetOpRef_t* ref,
    _Out_ enum NetOpState*  stateOut);

/**
 * @brief Fills in the work source of the engine, with the engine as its
 * context (see util/scheduler.h). One item is one step of work, in this order:
 * finish a closing endpoint, run a cancel, deliver a completion, start a
 * queued operation. Cancel and close come first so they make progress however
 * many operations are queued. The source has no deadline, and its quota and
 * DeadlineEndsPass are left for the caller to set. Worker only.
 */
__EXTERN void
NetOpGetWorkSource(
    _In_  NetOpEngine_t*        engine,
    _Out_ NetSchedulerSource_t* sourceOut);

/**
 * @brief Stops accepting new endpoints and operations and closes every
 * endpoint. Endpoints stay live until their operations end and the worker
 * drops their completions. Worker only.
 */
__EXTERN void
NetOpQuiesce(
    _In_ NetOpEngine_t* engine);

/**
 * @return true once all endpoints and operations have been freed and any
 *         pending wake hook has returned.
 */
__EXTERN bool
NetOpIsIdle(
    _In_ NetOpEngine_t* engine);

__EXTERN void
NetOpGetStats(
    _In_  NetOpEngine_t* engine,
    _Out_ NetOpStats_t*  statsOut);

#endif //!__NETD_OPERATIONS_OPERATION_H__
