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
 * The Internet socket layer: the layer as a module, socket record lifecycle
 * (open, close and release), the calls that hand incoming connections over,
 * pipe validation, the work source, the end of a pass and the shutdown of the
 * stack. Requests, published addresses and options live in control.c, and the
 * work of the stack worker for stream sockets in stream.c. See inet-private.h
 * for the records and the rules of the threads.
 */

#include "inet-private.h"
#include "../../base/util/testhook.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

/**
 * Records.
 */

oserr_t
NetInetResolveRecord(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ NetInetRecord_t**         recordOut)
{
    NetInetRecord_t* record;

    if (inet == NULL || ref == NULL || ref->Slot >= inet->Config.MaxSockets || ref->Generation == 0) {
        return OS_EINVALPARAMS;
    }
    record = &inet->Records[ref->Slot];
    if (atomic_load_explicit(&record->State, memory_order_acquire) != NET_INET_RECORD_OPEN ||
        atomic_load_explicit(&record->Generation, memory_order_relaxed) != ref->Generation) {
        return OS_ENOENT;
    }
    *recordOut = record;
    return OS_EOK;
}

// Takes a free record for a new socket. Returns NULL if every record is in use.
static NetInetRecord_t*
__TakeRecord(
    _In_ NetInet_t* inet)
{
    uint32_t i;

    for (i = 0; i < inet->Config.MaxSockets; i++) {
        int expected = NET_INET_RECORD_FREE;
        if (atomic_compare_exchange_strong(&inet->Records[i].State, &expected, NET_INET_RECORD_OPENING)) {
            return &inet->Records[i];
        }
    }
    return NULL;
}

// Fills in a record that was just taken. Nothing else touches a record in
// OPENING, so the fields are plain writes. Storing the next state publishes
// them.
static void
__SetupRecord(
    _In_ NetInetRecord_t*       record,
    _In_ enum NetInetSocketKind kind,
    _In_ uint64_t               key,
    _In_ const NetInetPipe_t*   send,
    _In_ const NetInetPipe_t*   receive)
{
    record->Kind = kind;
    record->Key = key;
    record->Send = *send;
    record->Receive = *receive;
    record->Request.Id = 0;
    atomic_store_explicit(&record->Request.State, NET_INET_REQUEST_IDLE, memory_order_relaxed);
    atomic_store_explicit(&record->LastError, OS_EOK, memory_order_relaxed);
    atomic_store_explicit(&record->PublishedLocal, 0, memory_order_relaxed);
    atomic_store_explicit(&record->PublishedPeer, 0, memory_order_relaxed);
    atomic_store_explicit(&record->Broadcast, NET_INET_BROADCAST_DENIED, memory_order_relaxed);
    atomic_store_explicit(&record->ShutdownRequests, 0, memory_order_relaxed);
    record->PipeState = NET_INET_PIPES_USABLE;
    memset(&record->Udp, 0, sizeof(record->Udp));
    record->Udp.State = NET_INET_UDP_NONE;
    record->Udp.Broadcast = NET_INET_BROADCAST_DENIED;
    record->Udp.HeldState = NET_INET_HELD_NONE;
    record->Udp.SendsInFlight = 0;
    memset(&record->Stream, 0, sizeof(record->Stream));
    record->Stream.State = NET_INET_STREAM_NONE;
    record->Stream.Receive = NET_INET_STREAM_RECEIVE_DELIVER;
}

// Gives a record its next generation, which makes every reference to an earlier
// socket of the slot stale. Only for a record in OPENING.
static uint64_t
__NextGeneration(
    _In_ NetInetRecord_t* record)
{
    uint64_t generation = atomic_load_explicit(&record->Generation, memory_order_relaxed) + 1;

    atomic_store_explicit(&record->Generation, generation, memory_order_relaxed);
    return generation;
}

NetInetRecord_t*
NetInetTakeIncomingRecord(
    _In_ NetInet_t* inet)
{
    static const NetInetPipe_t noPipe = { .Stream = NULL, .Capacity = 0 };
    NetInetRecord_t*           record;

    record = __TakeRecord(inet);
    if (record == NULL) {
        return NULL;
    }
    __SetupRecord(record, NET_INET_SOCKET_STREAM, 0, &noPipe, &noPipe);
    (void)__NextGeneration(record);
    return record;
}

// Tells if a pipe was given with a capacity its shared header shows.
static bool
__PipeIsValid(
    _In_ const NetInetPipe_t* pipe)
{
    return pipe != NULL && pipe->Stream != NULL && pipe->Capacity != 0 && pipe->Stream->capacity == pipe->Capacity;
}

void
NetInetBreakPipes(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ const char*      reason)
{
    if (record->PipeState == NET_INET_PIPES_BROKEN) {
        return;
    }
    record->PipeState = NET_INET_PIPES_BROKEN;
    inet->Stats.BrokenPipes++;
    WARNING("NET-INET: a pipe of socket %u (key %llu) shows %s, the socket stops using its pipes",
            (uint32_t)(record - inet->Records), (unsigned long long)record->Key, reason);
}

bool
NetInetPipeIsUsable(
    _In_ NetInet_t*           inet,
    _In_ NetInetRecord_t*     record,
    _In_ const NetInetPipe_t* pipe)
{
    if (record->PipeState == NET_INET_PIPES_BROKEN) {
        return false;
    }
    if (pipe->Stream->capacity == pipe->Capacity) {
        return true;
    }

    // The client changed the shared header. The libds functions trust it, so
    // the pipes of the socket are not used again.
    NetInetBreakPipes(inet, record, "another capacity than it was made with");
    return false;
}

/**
 * Opening and closing sockets.
 */

#ifdef NET_CORE_TEST_HOOKS
void (*NetInetTestBeforeOpen)(void);
#endif

// Tells if the shutdown of the stack has started.
static bool
__IsQuiescing(
    _In_ NetInet_t* inet)
{
    return atomic_load(&inet->State) == NET_INET_QUIESCING;
}

oserr_t
NetInetSetHooks(
    _In_ NetInet_t*            inet,
    _In_ const NetInetHooks_t* hooks)
{
    uint32_t i;

    if (inet == NULL || hooks == NULL || hooks->Released == NULL) {
        return OS_EINVALPARAMS;
    }
    for (i = 0; i < inet->Config.MaxSockets; i++) {
        if (atomic_load(&inet->Records[i].State) != NET_INET_RECORD_FREE) {
            return OS_EBUSY;
        }
    }
    inet->Hooks = *hooks;
    return OS_EOK;
}

oserr_t
NetInetSocketOpen(
    _In_  NetInet_t*             inet,
    _In_  enum NetInetSocketKind kind,
    _In_  uint64_t               key,
    _In_  const NetInetPipe_t*   send,
    _In_  const NetInetPipe_t*   receive,
    _Out_ NetInetSocketRef_t*    refOut)
{
    NetInetRecord_t* record;
    uint32_t         slot;

    if (inet == NULL || (kind != NET_INET_SOCKET_DATAGRAM && kind != NET_INET_SOCKET_STREAM) || refOut == NULL ||
        !__PipeIsValid(send) || !__PipeIsValid(receive)) {
        return OS_EINVALPARAMS;
    }

    record = __TakeRecord(inet);
    if (record == NULL) {
        return OS_EBUSY;
    }
    NET_TEST_HOOK(NetInetTestBeforeOpen);

    // The stack can start to shut down at any moment of an open. The state of
    // the layer is therefore looked at twice (see inet-private.h). This look
    // comes after the record was taken. If it misses the shutdown, the worker
    // sees the record and waits for it.
    if (__IsQuiescing(inet)) {
        atomic_store_explicit(&record->State, NET_INET_RECORD_FREE, memory_order_release);
        return OS_ENOTCONNECTED;
    }
    slot = (uint32_t)(record - inet->Records);
    __SetupRecord(record, kind, key, send, receive);
    refOut->Slot = slot;
    refOut->Generation = __NextGeneration(record);
    NET_TEST_HOOK(NetInetTestBeforeOpen);
    atomic_store(&record->State, NET_INET_RECORD_OPEN);

    // The shutdown closes the sockets that are open when it starts. If it came
    // before the store, it missed this one. The mark then makes the worker close
    // it.
    if (__IsQuiescing(inet)) {
        NetInetMarkSocket(inet, &inet->ReadyMask, slot);
    }
    return OS_EOK;
}

oserr_t
NetInetSocketClose(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref)
{
    NetInetRecord_t* record;
    int              expected = NET_INET_RECORD_OPEN;
    oserr_t          oserr;

    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    // The shutdown of the stack or another close can take the socket at this
    // moment. Only one of them gets it.
    if (!atomic_compare_exchange_strong(&record->State, &expected, NET_INET_RECORD_CLOSING)) {
        return OS_ENOENT;
    }
    // CLOSING is stored before the mark, so the worker that takes the mark
    // closes the socket. The worker can also see CLOSING earlier, through a mark
    // for something else. This mark is then a late one (see __ClearBits).
    NetInetMarkSocket(inet, &inet->ReadyMask, ref->Slot);
    return OS_EOK;
}

// Clears every bit of a socket, so no work is done for it any more. A bit that
// another thread sets after this can reach the next socket of the slot, which
// then looks at its pipes once for nothing.
static void
__ClearBits(
    _In_ NetInet_t* inet,
    _In_ uint32_t   slot)
{
    uint64_t bit = NetInetBit(slot);

    inet->TakenMask &= ~bit;
    inet->TakenCreditMask &= ~bit;
    inet->WaitMask &= ~bit;
    inet->NotifyMask &= ~bit;
    atomic_fetch_and(&inet->ReadyMask, ~bit);
    atomic_fetch_and(&inet->CreditMask, ~bit);
}

void
NetInetReturnRecord(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record)
{
    __ClearBits(inet, (uint32_t)(record - inet->Records));
    memset(&record->Send, 0, sizeof(record->Send));
    memset(&record->Receive, 0, sizeof(record->Receive));
    atomic_store_explicit(&record->State, NET_INET_RECORD_FREE, memory_order_release);
}

void
NetInetFreeRecord(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record)
{
    uint64_t key = record->Key;

    NetInetReturnRecord(inet, record);

    // The record can be in use again from here on, so only the copy of the key
    // is read.
    if (inet->Hooks.Released != NULL) {
        inet->Hooks.Released(inet->Hooks.Context, key);
    }
}

// Closes the UDP or TCP socket of a socket in CLOSING. The other bits of the
// socket are cleared first, so nothing is sent for it or reported any more. A
// request that waits in the slot never runs.
//
// A datagram socket ends here. Its UDP socket is closed before the record is
// freed, so no further datagrams touch the pipes, and no result of a datagram
// that is under way reaches the next socket of the record. A datagram that waited
// for room is not ended, since its pipe goes away with the socket. A stream socket
// can still have bytes to send, and its record then stays until TCP is done.
static void
__CloseSocket(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now)
{
    uint32_t slot = (uint32_t)(record - inet->Records);
    oserr_t  oserr;

    __ClearBits(inet, slot);
    if (record->Kind == NET_INET_SOCKET_STREAM) {
        NetInetStreamClose(inet, record, now);
        return;
    }

    if (record->Udp.State == NET_INET_UDP_OPEN) {
        oserr = NetUdpSocketClose(inet->Udp, &record->Udp.Socket);
        if (oserr != OS_EOK) {
            ERROR("NET-INET: closing the UDP socket of socket %u failed: %u", slot, oserr);
        }
        record->Udp.State = NET_INET_UDP_NONE;
    }

    NetInetFreeRecord(inet, record);
}

/**
 * Calls that mark a socket for the worker.
 */

void
NetInetMarkSocket(
    _In_ NetInet_t*             inet,
    _In_ atomic_uint_least64_t* mask,
    _In_ uint32_t               slot)
{
    uint64_t bit = NetInetBit(slot);
    uint64_t before = atomic_fetch_or(mask, bit);

    if ((before & bit) == 0) {
        inet->Services.WakeWorker(inet->Services.CoreContext);
    }
}

oserr_t
NetInetSocketSendReady(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref)
{
    NetInetRecord_t* record;
    oserr_t          oserr;

    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    NetInetMarkSocket(inet, &inet->ReadyMask, ref->Slot);
    return OS_EOK;
}

oserr_t
NetInetSocketReceiveCredit(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref)
{
    NetInetRecord_t* record;
    oserr_t          oserr;

    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (record->Kind != NET_INET_SOCKET_STREAM) {
        return OS_ENOTSUPPORTED;
    }
    NetInetMarkSocket(inet, &inet->CreditMask, ref->Slot);
    return OS_EOK;
}

oserr_t
NetInetSocketShutdown(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ enum NetInetShutdown      directions)
{
    NetInetRecord_t* record;
    oserr_t          oserr;

    if (directions != NET_INET_SHUTDOWN_RECEIVE && directions != NET_INET_SHUTDOWN_SEND &&
        directions != NET_INET_SHUTDOWN_BOTH) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (record->Kind != NET_INET_SOCKET_STREAM) {
        return OS_ENOTSUPPORTED;
    }
    // The worker publishes a peer for as long as the socket has a connection.
    if (atomic_load_explicit(&record->PublishedPeer, memory_order_acquire) == 0) {
        return OS_ENOTCONNECTED;
    }

    // The bits are set before the mark, so the worker that takes the mark sees
    // them.
    atomic_fetch_or(&record->ShutdownRequests, (int)directions);
    NetInetMarkSocket(inet, &inet->ReadyMask, ref->Slot);
    return OS_EOK;
}

/**
 * Incoming connections on their way to the caller and back. The calls run on
 * the thread of the caller. See inet-private.h for the states of the record.
 */

#ifdef NET_CORE_TEST_HOOKS
void (*NetInetTestBeforeOffer)(void);
#endif

// Moves a connection that was handed out to its next state. The reference must
// name it. Only one call gets it, so a connection cannot be opened and refused
// at once. Returns OS_EOK, OS_EINVALPARAMS for a missing argument or a slot out
// of range, or OS_ENOENT for a reference that names no such connection.
static oserr_t
__TakeOffered(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* incoming,
    _In_  enum NetInetRecordState   next,
    _Out_ NetInetRecord_t**         recordOut)
{
    NetInetRecord_t* record;
    int              expected = NET_INET_RECORD_OFFERED;

    if (inet == NULL || incoming == NULL || incoming->Slot >= inet->Config.MaxSockets ||
        incoming->Generation == 0) {
        return OS_EINVALPARAMS;
    }
    // The generation of a record in OFFERED does not change, so it is good as
    // long as the exchange finds that state.
    record = &inet->Records[incoming->Slot];
    if (atomic_load_explicit(&record->Generation, memory_order_relaxed) != incoming->Generation ||
        !atomic_compare_exchange_strong(&record->State, &expected, next)) {
        return OS_ENOENT;
    }
    *recordOut = record;
    return OS_EOK;
}

oserr_t
NetInetSocketNextIncoming(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* listener,
    _Out_ NetInetSocketRef_t*       incomingOut)
{
    NetInetRecord_t* record;
    uint64_t         wanted;
    uint32_t         i;
    int              expected;
    oserr_t          oserr;

    if (incomingOut == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInetResolveRecord(inet, listener, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }

    wanted = NetInetPackListener(listener->Slot, listener->Generation);
    for (i = 0; i < inet->Config.MaxSockets; i++) {
        record = &inet->Records[i];
        if (atomic_load_explicit(&record->State, memory_order_acquire) != NET_INET_RECORD_INCOMING ||
            atomic_load_explicit(&record->Listener, memory_order_relaxed) != wanted) {
            continue;
        }
#ifdef NET_CORE_TEST_HOOKS
        if (NetInetTestBeforeOffer != NULL) {
            NetInetTestBeforeOffer();
        }
#endif
        expected = NET_INET_RECORD_INCOMING;
        if (!atomic_compare_exchange_strong(&record->State, &expected, NET_INET_RECORD_OFFERED)) {
            // The listener closed meanwhile, and the worker took the record.
            continue;
        }

        // The worker may even have used the record again for a connection of
        // another listener. The connection cannot be put back, because that
        // listener may have closed since and would not find it any more. It is
        // refused, and its peer tries again.
        if (atomic_load_explicit(&record->Listener, memory_order_relaxed) != wanted) {
            atomic_store_explicit(&record->State, NET_INET_RECORD_REFUSED, memory_order_release);
            NetInetMarkSocket(inet, &inet->ReadyMask, i);
            continue;
        }
        incomingOut->Slot = i;
        incomingOut->Generation = atomic_load_explicit(&record->Generation, memory_order_relaxed);
        return OS_EOK;
    }
    return OS_ENOENT;
}

oserr_t
NetInetSocketOpenIncoming(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* incoming,
    _In_ uint64_t                  key,
    _In_ const NetInetPipe_t*      send,
    _In_ const NetInetPipe_t*      receive)
{
    NetInetRecord_t* record;
    oserr_t          oserr;

    if (!__PipeIsValid(send) || !__PipeIsValid(receive)) {
        return OS_EINVALPARAMS;
    }
    oserr = __TakeOffered(inet, incoming, NET_INET_RECORD_OPENING, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The worker wrote everything else. The request slot is in use until the end
    // of the handshake was taken from it.
    record->Key = key;
    record->Send = *send;
    record->Receive = *receive;
    atomic_store_explicit(&record->Request.State, NET_INET_REQUEST_PENDING, memory_order_relaxed);
    // The worker always gets a mark, so it also closes a socket that is opened
    // while the stack shuts down. The state of the layer is not looked at here.
    atomic_store_explicit(&record->State, NET_INET_RECORD_OPEN, memory_order_release);
    NetInetMarkSocket(inet, &inet->ReadyMask, incoming->Slot);
    return OS_EOK;
}

oserr_t
NetInetSocketRefuseIncoming(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* incoming)
{
    NetInetRecord_t* record;
    oserr_t          oserr;

    oserr = __TakeOffered(inet, incoming, NET_INET_RECORD_REFUSED, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    NetInetMarkSocket(inet, &inet->ReadyMask, incoming->Slot);
    return OS_EOK;
}

/**
 * The work source and the end of a pass.
 */

static bool
__HasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetInet_t* inet = context;

    return inet->TakenMask != 0 || inet->TakenCreditMask != 0 ||
           atomic_load_explicit(&inet->ReadyMask, memory_order_relaxed) != 0 ||
           atomic_load_explicit(&inet->CreditMask, memory_order_relaxed) != 0;
}

// Does one work item of a socket. ready and credit hold its bit when the mask
// of that name had it, and are zero otherwise. A ready bit does not say what it
// was set for, so the request slot and the send pipe are both looked at. The
// request comes first, so a datagram of the same item leaves from the address
// that a bind just set. A closing socket is closed and gets no other work. A bit
// can outlive its socket (see __ClearBits). It is ignored when the record is
// free, being opened or an incoming connection that the caller has or did not
// take yet. State is read first, since the fields of a record that is being
// opened belong to the thread that opens it. A socket that is closed after this
// read is served as an open one. The mark of the close then serves it again.
static void
__ServeSocket(
    _In_ NetInet_t* inet,
    _In_ uint32_t   slot,
    _In_ uint64_t   ready,
    _In_ uint64_t   credit,
    _In_ uint64_t   now)
{
    NetInetRecord_t* record = &inet->Records[slot];
    int              state = atomic_load_explicit(&record->State, memory_order_acquire);

    if (state == NET_INET_RECORD_REFUSED) {
        NetInetStreamRefuse(inet, record);
        return;
    }
    if (state == NET_INET_RECORD_OPEN && __IsQuiescing(inet)) {
        // The socket was opened while the shutdown started. If the exchange
        // fails, its caller closed it at this moment, and the state is the same.
        (void)atomic_compare_exchange_strong(&record->State, &state, NET_INET_RECORD_CLOSING);
        state = NET_INET_RECORD_CLOSING;
    }
    if (state == NET_INET_RECORD_CLOSING) {
        __CloseSocket(inet, record, now);
        return;
    }
    if (state != NET_INET_RECORD_OPEN) {
        return;
    }
    if (credit != 0 && record->Kind == NET_INET_SOCKET_STREAM) {
        NetInetStreamCredit(inet, record);
    }
    if (ready == 0) {
        return;
    }
    NetInetRunRequest(inet, record, now);
    if (record->Kind == NET_INET_SOCKET_STREAM) {
        NetInetStreamServe(inet, record, now);
    } else {
        NetInetSendFromPipe(inet, slot, now);
    }
}

// Takes every bit of a mask that other threads set. An empty mask, which is the
// usual case for CreditMask, costs one load.
static uint64_t
__TakeMask(
    _In_ atomic_uint_least64_t* mask)
{
    if (atomic_load_explicit(mask, memory_order_relaxed) == 0) {
        return 0;
    }
    return atomic_exchange(mask, 0);
}

// Serves marked sockets in slot order, one per work item and for both masks at
// once. ReadyMask and CreditMask are taken again only after every socket that
// was taken before has been served, preventing one busy socket from starving
// others.
static void
__RunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetInet_t* inet = context;
    uint64_t   taken = inet->TakenMask | inet->TakenCreditMask;
    uint64_t   ready;
    uint64_t   credit;
    uint32_t   slot;

    if (taken == 0) {
        inet->TakenMask = __TakeMask(&inet->ReadyMask);
        inet->TakenCreditMask = __TakeMask(&inet->CreditMask);
        taken = inet->TakenMask | inet->TakenCreditMask;
        if (taken == 0) {
            return;
        }
    }
    slot = (uint32_t)__builtin_ctzll(taken);
    ready = inet->TakenMask & NetInetBit(slot);
    credit = inet->TakenCreditMask & NetInetBit(slot);
    inet->TakenMask &= ~ready;
    inet->TakenCreditMask &= ~credit;
    __ServeSocket(inet, slot, ready, credit, now);
}

// Notifies each socket once for everything written to its receive pipe during
// the pass. See NetModule_t.OnPassEnd.
static void
__OnPassEnd(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetInetNotifyReceived(context);
}

/**
 * The layer as a module.
 */

// Runs once when the shutdown of the stack starts, after UDP and TCP have
// quiesced. Closes every open socket. The state is stored before the records are
// looked at, so an open that this misses sees the state and marks its socket.
// The UDP and TCP sockets are closed in work items, since a close needs the time
// and this function gets none. The shutdown runs passes after this, so the
// worker needs no wake. A socket that its caller closed has a mark or gets one.
// See NetModule_t.Quiesce.
static void
__Quiesce(
    _In_ void* context)
{
    NetInet_t* inet = context;
    uint32_t   i;
    int        expected;

    atomic_store(&inet->State, NET_INET_QUIESCING);
    for (i = 0; i < inet->Config.MaxSockets; i++) {
        expected = NET_INET_RECORD_OPEN;
        if (atomic_compare_exchange_strong(&inet->Records[i].State, &expected, NET_INET_RECORD_CLOSING)) {
            inet->TakenMask |= NetInetBit(i);
        }
    }
    NetInetStreamQuiesce(inet);
}

// Returns true when every socket record is free. A record that another thread is
// opening or got from NetInetSocketNextIncoming keeps the stack as well.
static bool
__IsIdle(
    _In_ void* context)
{
    NetInet_t* inet = context;
    uint32_t   i;

    for (i = 0; i < inet->Config.MaxSockets; i++) {
        if (atomic_load(&inet->Records[i].State) != NET_INET_RECORD_FREE) {
            return false;
        }
    }
    return true;
}

static void
__Free(
    _In_ NetInet_t* inet)
{
    free(inet->Records);
    free(inet);
}

static void
__Destroy(
    _In_ void* context)
{
    __Free(context);
}

static bool
__ConfigIsValid(
    _In_ const NetInetConfig_t* config)
{
    return config->MaxSockets != 0 && config->MaxSockets <= NET_INET_MAX_SOCKETS &&
           config->SendsPerSocket != 0 && config->SendBudget != 0;
}

oserr_t
NetInetAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetUdp_t*                  udp,
    _In_  NetTcp_t*                  tcp,
    _In_  const NetInetConfig_t*     config,
    _Out_ NetInet_t**                inetOut)
{
    NetModule_t module;
    NetInet_t*  inet;
    uint32_t    i;
    oserr_t     oserr;

    if (services == NULL || udp == NULL || tcp == NULL || config == NULL || inetOut == NULL ||
        !__ConfigIsValid(config)) {
        return OS_EINVALPARAMS;
    }

    inet = calloc(1, sizeof(NetInet_t));
    if (inet == NULL) {
        ERROR("NET-INET: failed to allocate the Internet socket layer");
        return OS_EOOM;
    }
    inet->Records = calloc(config->MaxSockets, sizeof(NetInetRecord_t));
    if (inet->Records == NULL) {
        ERROR("NET-INET: failed to allocate %u socket records", config->MaxSockets);
        free(inet);
        return OS_EOOM;
    }
    inet->Services = *services;
    inet->Config = *config;
    inet->Udp = udp;
    inet->Tcp = tcp;
    atomic_init(&inet->State, NET_INET_ACCEPTING);
    atomic_init(&inet->ReadyMask, 0);
    atomic_init(&inet->CreditMask, 0);
    for (i = 0; i < config->MaxSockets; i++) {
        inet->Records[i].Inet = inet;
        atomic_init(&inet->Records[i].State, NET_INET_RECORD_FREE);
        atomic_init(&inet->Records[i].Generation, 0);
    }

    memset(&module, 0, sizeof(module));
    module.Name = "inet";
    module.Context = inet;
    module.Work = (NetSchedulerSource_t) { .Context = inet, .HasWork = __HasWork, .RunOne = __RunOne };
    module.OnPassEnd = __OnPassEnd;
    module.Quiesce = __Quiesce;
    module.IsIdle = __IsIdle;
    module.Destroy = __Destroy;
    oserr = services->AddModule(services->CoreContext, &module, NULL);
    if (oserr != OS_EOK) {
        ERROR("NET-INET: adding the Internet socket layer to the stack failed: %u", oserr);
        __Free(inet);
        return oserr;
    }

    // Only a layer that the stack took is told about room, since UDP keeps the
    // pointer.
    NetUdpSetRoomFunction(udp, NetInetOnUdpRoom, inet);
    *inetOut = inet;
    return OS_EOK;
}

void
NetInetGetStats(
    _In_  NetInet_t*      inet,
    _Out_ NetInetStats_t* statsOut)
{
    uint32_t i;

    *statsOut = inet->Stats;
    statsOut->Sockets = 0;
    for (i = 0; i < inet->Config.MaxSockets; i++) {
        if (atomic_load(&inet->Records[i].State) != NET_INET_RECORD_FREE) {
            statsOut->Sockets++;
        }
    }
}
