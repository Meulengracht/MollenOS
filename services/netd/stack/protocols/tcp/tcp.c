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
 * The TCP module, its records and the calls of the layer: open, bind,
 * listen, connect, the incoming connections, the credit of the receive
 * window, shutdown and close. Received
 * segments are in input.c, sending in output.c and the deadlines in timer.c.
 */

#include "tcp-private.h"
#include <ddk/utils.h>
#include <ds/hash_sip.h>
#include <stdlib.h>
#include <string.h>

void
NetTcpReleasePacket(
    _In_    NetTcp_t*       tcp,
    _InOut_ NetPacketRef_t* packet,
    _In_    const char*     what)
{
    NetPacketDiscard(tcp->Services.Packets, packet, "NET-TCP", what);
}

/**
 * Records.
 */

uint64_t
NetTcpGetGeneration(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot)
{
    return tcp->Slots.Status[slot].Generation;
}

bool
NetTcpIsCurrent(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  generation)
{
    return NetSlotTableIsCurrent(&tcp->Slots, slot, generation);
}

NetTcpRecord_t*
NetTcpResolveSocket(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref)
{
    NetTcpRecord_t* record = NetSlotTableResolve(&tcp->Slots, ref->Slot, ref->Generation);

    if (record == NULL || record->SocketState != NET_TCP_SOCKET_OPEN) {
        return NULL;
    }
    return record;
}

bool
NetTcpHasBuffers(
    _In_ const NetTcpRecord_t* record)
{
    return record->SocketState == NET_TCP_SOCKET_OPEN || record->SocketState == NET_TCP_SOCKET_CLOSING;
}

// Resolves a reference to a record in any SocketState, for the incoming
// calls, which take OFFERED records.
static NetTcpRecord_t*
__ResolveRecord(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref)
{
    return NetSlotTableResolve(&tcp->Slots, ref->Slot, ref->Generation);
}

uint32_t
NetTcpFirstSequence(
    _In_ NetTcp_t*             tcp,
    _In_ const NetPortTuple_t* tuple,
    _In_ uint64_t              now)
{
    uint8_t  data[2 * NET_IPV6_SIZE + 4];
    uint32_t size = NetAddressGetSize(tuple->LocalAddress.Family);
    uint32_t clock;
    uint64_t hash;

    // RFC 6528 section 3: ISN = M + F(localip, localport, remoteip,
    // remoteport, secretkey). F is SipHash with the 128-bit key of the module
    // and M a clock that advances every 4 microseconds.
    memcpy(&data[0], tuple->LocalAddress.Bytes, size);
    memcpy(&data[size], tuple->RemoteAddress.Bytes, size);
    data[2 * size] = (uint8_t)(tuple->LocalPort >> 8);
    data[2 * size + 1] = (uint8_t)(tuple->LocalPort & 0xFF);
    data[2 * size + 2] = (uint8_t)(tuple->RemotePort >> 8);
    data[2 * size + 3] = (uint8_t)(tuple->RemotePort & 0xFF);
    hash = siphash_64(data, 2 * size + 4, tcp->SequenceKey);

    clock = (uint32_t)(now / NET_TCP_SEQUENCE_CLOCK_NANOSECONDS);
    return NetTcpSequenceAdd(clock, (uint32_t)hash);
}

// Gives every field of a record that was just taken its starting value.
static void
__InitRecord(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record)
{
    memset(record, 0, sizeof(NetTcpRecord_t));
    record->Port = NET_PORT_REF_INVALID;
    record->IncomingFirst = NET_SLOT_NONE;
    record->IncomingLast = NET_SLOT_NONE;
    record->IncomingNext = NET_SLOT_NONE;
    record->RetransmitDeadline = NET_TIME_NONE;
    record->AckDeadline = NET_TIME_NONE;
    record->LifeDeadline = NET_TIME_NONE;
    record->TimerDeadline = NET_TIME_NONE;
    record->RetransmitTimeout = tcp->Config.RetransmitFirstNanoseconds;
    record->TimedSince = NET_TIME_NONE;
    record->LastDataSent = NET_TIME_NONE;
    record->PassNext = NET_SLOT_NONE;
}

// Frees the record without a socket in TIME-WAIT whose TIME-WAIT ends first,
// so a new record can take its slot. Only runs when every record is in use,
// which is rare, so the table is searched instead of keeping a list.
// Returns false if no such record exists.
static bool
__ReclaimTimeWait(
    _In_ NetTcp_t* tcp)
{
    uint32_t oldest = NET_SLOT_NONE;
    uint32_t slot;

    for (slot = 0; slot < tcp->Config.MaxSockets; slot++) {
        const NetTcpRecord_t* record = &tcp->Records[slot];
        if (!NetSlotTableIsUsed(&tcp->Slots, slot) || record->State != NET_TCP_STATE_TIME_WAIT ||
            record->SocketState != NET_TCP_SOCKET_DETACHED) {
            continue;
        }
        if (oldest == NET_SLOT_NONE || record->LifeDeadline < tcp->Records[oldest].LifeDeadline) {
            oldest = slot;
        }
    }
    if (oldest == NET_SLOT_NONE) {
        return false;
    }
    tcp->Stats.TimeWaitReclaimed++;
    NetTcpFreeRecord(tcp, oldest);
    return true;
}

// Takes a free record, with its timer queue entry. When every record is in
// use, the oldest TIME-WAIT record without a socket gives up its slot.
// Returns OS_EOK, or OS_EBUSY when no record or timer entry is free.
static oserr_t
__TakeRecord(
    _In_  NetTcp_t* tcp,
    _Out_ uint32_t* slotOut)
{
    uint64_t generation;
    uint32_t slot;
    oserr_t  oserr;

    if (!NetSlotTableHasFree(&tcp->Slots) && !__ReclaimTimeWait(tcp)) {
        return OS_EBUSY;
    }
    oserr = NetSlotTableTake(&tcp->Slots, &slot, &generation);
    if (oserr != OS_EOK) {
        // A slot was free or was just freed, so the table is inconsistent.
        ERROR("NET-TCP: no record could be taken after one was free: %u", oserr);
        return OS_EBUSY;
    }
    __InitRecord(tcp, &tcp->Records[slot]);

    // The entry is taken now, so no later step of the connection can find
    // the timer queue full. NetTcpAddTimer logs a failure.
    oserr = NetTcpAddTimer(tcp, slot);
    if (oserr != OS_EOK) {
        NetSlotTableRelease(&tcp->Slots, slot);
        return OS_EBUSY;
    }
    *slotOut = slot;
    return OS_EOK;
}

// Takes a connection of a listener off the list of its WAITING connections.
static void
__UnlinkWaiting(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* listener,
    _In_ uint32_t        slot)
{
    uint32_t previous = NET_SLOT_NONE;
    uint32_t current = listener->IncomingFirst;

    // The list holds at most the backlog of the listener.
    while (current != NET_SLOT_NONE && current != slot) {
        previous = current;
        current = tcp->Records[current].IncomingNext;
    }
    if (current == NET_SLOT_NONE) {
        ERROR("NET-TCP: record %u is not on the list of its listener", slot);
        return;
    }
    if (previous == NET_SLOT_NONE) {
        listener->IncomingFirst = tcp->Records[slot].IncomingNext;
    } else {
        tcp->Records[previous].IncomingNext = tcp->Records[slot].IncomingNext;
    }
    if (listener->IncomingLast == slot) {
        listener->IncomingLast = previous;
    }
    tcp->Records[slot].IncomingNext = NET_SLOT_NONE;
}

// Stops counting a connection against the backlog of its listener: its
// handshake ended or the connection did. The listener may be gone already.
static void
__LeaveBacklog(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record)
{
    NetTcpRecord_t* listener;

    if (record->Listener.Generation == 0) {
        return;
    }
    listener = __ResolveRecord(tcp, &record->Listener);
    if (listener != NULL && listener->OpenKind == NET_TCP_OPEN_LISTEN) {
        if (record->SocketState == NET_TCP_SOCKET_WAITING) {
            __UnlinkWaiting(tcp, listener, (uint32_t)(record - tcp->Records));
        }
        listener->IncomingCount--;
    }
    record->Listener.Slot = 0;
    record->Listener.Generation = 0;
}

// Takes a record off the pass list of the module.
static void
__UnlinkPass(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot)
{
    uint32_t previous = NET_SLOT_NONE;
    uint32_t current = tcp->PassFirst;

    // The list only holds the records that a segment or timer marked in this
    // pass.
    while (current != NET_SLOT_NONE && current != slot) {
        previous = current;
        current = tcp->Records[current].PassNext;
    }
    if (current == NET_SLOT_NONE) {
        ERROR("NET-TCP: record %u is marked but not on the pass list", slot);
        return;
    }
    if (previous == NET_SLOT_NONE) {
        tcp->PassFirst = tcp->Records[slot].PassNext;
    } else {
        tcp->Records[previous].PassNext = tcp->Records[slot].PassNext;
    }
    tcp->Records[slot].PassNext = NET_SLOT_NONE;
    tcp->Records[slot].PassWork = 0;
}

// Stops counting a record that waits for room, when the record ends.
static void
__LeaveBlocked(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record)
{
    if (record->SendBlock == NET_TCP_SEND_BLOCK_NO_ROOM) {
        tcp->RecordsBlocked--;
    }
    record->SendBlock = NET_TCP_SEND_BLOCK_NONE;
}

// Removes the port entry of a record. A connection that ended no longer
// receives, and its port is free at once.
static void
__RemovePort(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    oserr_t         oserr;

    if (!NetPortRefIsValid(&record->Port)) {
        return;
    }
    oserr = NetPortTableRemove(tcp->Ports, &record->Port);
    if (oserr != OS_EOK) {
        // Only this module removes the entries of its records.
        ERROR("NET-TCP: removing the port entry of record %u failed: %u", slot, oserr);
    }
    record->Port = NET_PORT_REF_INVALID;
}

void
NetTcpFreeRecord(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    __RemovePort(tcp, slot);
    __LeaveBacklog(tcp, record);
    __LeaveBlocked(tcp, record);
    if (record->PassWork != 0) {
        __UnlinkPass(tcp, slot);
    }
    NetTcpRemoveTimer(tcp, slot);
    record->SocketState = NET_TCP_SOCKET_FREE;
    NetSlotTableRelease(&tcp->Slots, slot);
}

// Ends the connection of a record that a socket keeps: the record goes to
// CLOSED and lets go of its port entry, its backlog place and its deadlines.
// Segments on their way still leave. Its timer entry stays parked until the
// layer closes it.
static void
__EndRecord(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    __RemovePort(tcp, slot);
    __LeaveBacklog(tcp, record);
    __LeaveBlocked(tcp, record);
    if (record->PassWork != 0) {
        __UnlinkPass(tcp, slot);
    }
    NetTcpClearDeadlines(tcp, slot);
    record->State = NET_TCP_STATE_CLOSED;
}

/**
 * Events and the end of a connection.
 */

static void
__CallEvent(
    _In_ const NetTcpHandlers_t* handlers,
    _In_ uint64_t                now,
    _In_ enum NetTcpEventKind    kind,
    _In_ oserr_t                 status)
{
    NetTcpEvent_t event = { .Kind = kind, .Status = status };

    handlers->Event(handlers->Context, now, &event);
}

void
NetTcpRaiseEvent(
    _In_ NetTcp_t*            tcp,
    _In_ uint32_t             slot,
    _In_ uint64_t             now,
    _In_ enum NetTcpEventKind kind,
    _In_ oserr_t              status)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (record->SocketState != NET_TCP_SOCKET_OPEN) {
        return;
    }
    __CallEvent(&record->Handlers, now, kind, status);
}

// Tells if a record is the connect of a socket that has not finished: its
// SYN was not acknowledged yet.
static bool
__IsConnecting(
    _In_ const NetTcpRecord_t* record)
{
    return record->OpenKind == NET_TCP_OPEN_ACTIVE &&
           record->SendUnacknowledged == record->InitialSendSequence &&
           (record->State == NET_TCP_STATE_SYN_SENT || record->State == NET_TCP_STATE_SYN_RECEIVED);
}

// Frees a record that no OPEN socket keeps. A CLOSING socket gets RELEASED
// with status. The functions are copied first, since the record is gone when
// the layer hears of it.
static void
__FreeAndRelease(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ oserr_t   status,
    _In_ uint64_t  now)
{
    NetTcpRecord_t*  record = &tcp->Records[slot];
    NetTcpHandlers_t handlers = record->Handlers;
    bool             closing = record->SocketState == NET_TCP_SOCKET_CLOSING;

    NetTcpFreeRecord(tcp, slot);
    if (closing) {
        __CallEvent(&handlers, now, NET_TCP_EVENT_RELEASED, status);
    }
}

void
NetTcpEndConnection(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ oserr_t   status,
    _In_ uint64_t  now)
{
    NetTcpRecord_t*      record = &tcp->Records[slot];
    enum NetTcpEventKind kind;

    if (record->SocketState != NET_TCP_SOCKET_OPEN) {
        __FreeAndRelease(tcp, slot, status, now);
        return;
    }

    // The socket keeps the record in CLOSED until the layer closes it, and
    // reads the error from it.
    kind = __IsConnecting(record) ? NET_TCP_EVENT_CONNECT_FAILED : NET_TCP_EVENT_ABORTED;
    __EndRecord(tcp, slot);
    record->LastError = status;
    NetTcpRaiseEvent(tcp, slot, now, kind, status);
}

void
NetTcpAbortConnection(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ oserr_t   status,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (record->State != NET_TCP_STATE_CLOSED && record->State != NET_TCP_STATE_LISTEN &&
        record->State != NET_TCP_STATE_SYN_SENT) {
        NetTcpSendRecordReset(tcp, slot, now);
    }
    NetTcpEndConnection(tcp, slot, status, now);
}

void
NetTcpFinishConnection(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (record->SocketState != NET_TCP_SOCKET_OPEN) {
        __FreeAndRelease(tcp, slot, OS_EOK, now);
        return;
    }
    // An OPEN socket hears nothing of an orderly end. It reads CLOSED, and
    // the peer closed its side earlier with PEER_CLOSED.
    __EndRecord(tcp, slot);
}

void
NetTcpReleaseSocket(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t*  record = &tcp->Records[slot];
    NetTcpHandlers_t handlers;

    if (record->SocketState != NET_TCP_SOCKET_CLOSING) {
        return;
    }
    handlers = record->Handlers;
    memset(&record->Handlers, 0, sizeof(record->Handlers));
    record->SocketState = NET_TCP_SOCKET_DETACHED;
    if (record->State == NET_TCP_STATE_FIN_WAIT_2) {
        // Nobody can close the connection any more, so FIN-WAIT-2 gets a
        // limit (design section 4).
        NetTcpSetLifeDeadline(tcp, slot, tcp->Config.FinWait2Nanoseconds, now);
    }
    __CallEvent(&handlers, now, NET_TCP_EVENT_RELEASED, OS_EOK);
}

void
NetTcpEnterState(
    _In_ NetTcp_t*        tcp,
    _In_ uint32_t         slot,
    _In_ enum NetTcpState state,
    _In_ uint64_t         now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    record->State = state;
    switch (state) {
        case NET_TCP_STATE_ESTABLISHED:
            // The handshake ended, so a connection of a listener stops
            // counting against its backlog. Text may follow from now on: a
            // full segment of the peer is taken to be the smaller of the
            // MSS this side announced and 536 bytes until a larger one
            // arrives (Linux tcp_initialize_rcv_mss starts at 536 too).
            __LeaveBacklog(tcp, record);
            record->ReceiveMss = record->LocalMss < NET_TCP_DEFAULT_MSS ? record->LocalMss : NET_TCP_DEFAULT_MSS;
            // RFC 6298 section 5.7: a handshake whose SYN or SYN-ACK was sent
            // again gave no round trip sample (Karn's rule), so the data
            // starts with the longer time. Linux does the same when it has no
            // sample (tcp_init_metrics).
            if (record->HandshakeRetries != 0) {
                record->RetransmitTimeout = tcp->Config.RetransmitFallbackNanoseconds;
            }
            NetTcpCongestionStart(tcp, record);
            NetTcpMarkPass(tcp, slot, NET_TCP_PASS_SEND);
            tcp->Stats.Established++;
            break;
        case NET_TCP_STATE_FIN_WAIT_2:
            if (record->SocketState == NET_TCP_SOCKET_DETACHED) {
                NetTcpSetLifeDeadline(tcp, slot, tcp->Config.FinWait2Nanoseconds, now);
            }
            break;
        case NET_TCP_STATE_TIME_WAIT:
            // RFC 9293 section 3.10.7.4: start the time-wait timer. Both
            // FINs are acknowledged here, so no retransmission runs. A peer
            // that does not get the last acknowledgment sends its FIN again,
            // which restarts the timer.
            NetTcpSetLifeDeadline(tcp, slot, tcp->Config.TimeWaitNanoseconds, now);
            break;
        default:
            break;
    }
}

/**
 * Incoming connections.
 */

oserr_t
NetTcpTakeIncoming(
    _In_  NetTcp_t*                  tcp,
    _In_  uint32_t                   listener,
    _In_  const NetPortTuple_t*      received,
    _In_  const NetTcpSegmentInfo_t* segment,
    _In_  uint64_t                   now,
    _Out_ uint32_t*                  slotOut)
{
    NetTcpRecord_t* listenerRecord = &tcp->Records[listener];
    NetTcpRecord_t* record;
    NetPortEntry_t  entry;
    uint32_t        slot;
    oserr_t         oserr;

    if (listenerRecord->IncomingCount >= listenerRecord->Backlog) {
        return OS_EOVERFLOW;
    }
    oserr = __TakeRecord(tcp, &slot);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The ACCEPTED entry finds the connection by all four values, so a SYN
    // that the peer sends again reaches this record and not the listener.
    oserr = NetPortTableAdd(tcp->Ports, NET_PORT_ACCEPTED, received, slot, &entry);
    if (oserr != OS_EOK) {
        // The table has a place for every record, and the lookup found no
        // entry with these four values, so this is not expected.
        ERROR("NET-TCP: adding the entry of an incoming connection failed: %u", oserr);
        NetTcpFreeRecord(tcp, slot);
        return OS_EBUSY;
    }

    // RFC 9293 section 3.10.7.2: RCV.NXT = SEG.SEQ + 1 and IRS = SEG.SEQ. The
    // send side is set when the layer opens the connection.
    record = &tcp->Records[slot];
    record->SocketState = NET_TCP_SOCKET_WAITING;
    record->State = NET_TCP_STATE_SYN_RECEIVED;
    record->OpenKind = NET_TCP_OPEN_PASSIVE;
    record->Port = entry.Self;
    record->Tuple = entry.Tuple;
    record->InitialReceiveSequence = segment->Sequence;
    record->ReceiveNext = NetTcpSequenceAdd(segment->Sequence, 1);
    record->SendWindow = segment->Window;
    record->SendWindowSequence = segment->Sequence;
    record->MaxSendWindow = segment->Window;
    record->SendMss = segment->Mss != 0 ? segment->Mss : NET_TCP_DEFAULT_MSS;
    record->Listener.Slot = listener;
    record->Listener.Generation = NetTcpGetGeneration(tcp, listener);

    if (listenerRecord->IncomingLast == NET_SLOT_NONE) {
        listenerRecord->IncomingFirst = slot;
    } else {
        tcp->Records[listenerRecord->IncomingLast].IncomingNext = slot;
    }
    listenerRecord->IncomingLast = slot;
    listenerRecord->IncomingCount++;

    NetTcpSetLifeDeadline(tcp, slot, tcp->Config.IncomingNanoseconds, now);
    *slotOut = slot;
    return OS_EOK;
}

// Frees the connections of a listener that wait for the layer, WAITING and
// OFFERED, when the listener closes. Connections the layer opened are its
// sockets and stay. OFFERED ones are on no list, so the table is searched,
// which a close of a listener can afford.
static void
__DropIncoming(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  listener)
{
    uint64_t generation = NetTcpGetGeneration(tcp, listener);
    uint32_t slot;

    for (slot = 0; slot < tcp->Config.MaxSockets; slot++) {
        const NetTcpRecord_t* record = &tcp->Records[slot];
        if (!NetSlotTableIsUsed(&tcp->Slots, slot) || record->Listener.Slot != listener ||
            record->Listener.Generation != generation) {
            continue;
        }
        if (record->SocketState == NET_TCP_SOCKET_WAITING || record->SocketState == NET_TCP_SOCKET_OFFERED) {
            NetTcpFreeRecord(tcp, slot);
        }
    }
}

/**
 * Sockets.
 */

// Checks the functions of a socket. All seven are required.
static bool
__HandlersAreValid(
    _In_ const NetTcpHandlers_t* handlers)
{
    return handlers->SendLength != NULL && handlers->SendSpans != NULL && handlers->SendConsume != NULL &&
           handlers->ReceiveSpace != NULL && handlers->ReceiveSpans != NULL && handlers->ReceiveCommit != NULL &&
           handlers->Event != NULL;
}

oserr_t
NetTcpSocketOpen(
    _In_  NetTcp_t*               tcp,
    _In_  const NetTcpHandlers_t* handlers,
    _Out_ NetTcpSocketRef_t*      refOut)
{
    NetTcpRecord_t* record;
    uint32_t        slot;
    oserr_t         oserr;

    if (tcp == NULL || handlers == NULL || refOut == NULL || !__HandlersAreValid(handlers)) {
        return OS_EINVALPARAMS;
    }
    if (tcp->State != NET_TCP_MODULE_RUNNING) {
        return OS_ENOTCONNECTED;
    }

    oserr = __TakeRecord(tcp, &slot);
    if (oserr != OS_EOK) {
        // OS_EBUSY: every record is in use, or the timer queue is full.
        return oserr;
    }
    record = &tcp->Records[slot];
    record->SocketState = NET_TCP_SOCKET_OPEN;
    record->Handlers = *handlers;
    refOut->Slot = slot;
    refOut->Generation = NetTcpGetGeneration(tcp, slot);
    return OS_EOK;
}

// Adds a BOUND entry for a record. The port table checks conflicts and picks
// an ephemeral port when port is 0.
static oserr_t
__BindRecord(
    _In_ NetTcp_t*           tcp,
    _In_ uint32_t            slot,
    _In_ const NetAddress_t* local,
    _In_ uint16_t            port)
{
    NetPortTuple_t tuple;
    NetPortEntry_t entry;
    oserr_t        oserr;

    memset(&tuple, 0, sizeof(tuple));
    tuple.LocalAddress = *local;
    tuple.LocalPort = port;
    oserr = NetPortTableAdd(tcp->Ports, NET_PORT_BOUND, &tuple, slot, &entry);
    if (oserr != OS_EOK) {
        return oserr;
    }
    tcp->Records[slot].Port = entry.Self;
    tcp->Records[slot].Tuple = entry.Tuple;
    return OS_EOK;
}

oserr_t
NetTcpSocketBind(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ const NetAddress_t*      local,
    _In_ uint16_t                 port)
{
    NetAddressEntry_t assigned;
    NetTcpRecord_t*   record;
    oserr_t           oserr;

    if (tcp == NULL || ref == NULL || local == NULL) {
        return OS_EINVALPARAMS;
    }
    if (tcp->State != NET_TCP_MODULE_RUNNING) {
        return OS_ENOTCONNECTED;
    }
    record = NetTcpResolveSocket(tcp, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (NetPortRefIsValid(&record->Port) || record->OpenKind != NET_TCP_OPEN_NONE) {
        // POSIX bind returns EINVAL for a socket that is already bound.
        return OS_EINVALPARAMS;
    }

    // The wildcard is allowed. Any other address must be assigned to this host.
    if (!NetAddressIsValid(local)) {
        return OS_EINVALPARAMS;
    }
    if (local->Family != NET_FAMILY_IPV4) {
        return OS_EAFNOSUPPORT;
    }
    if (!NetAddressIsUnspecified(local)) {
        oserr = NetAddressTableFindLocal(tcp->Services.Addresses, local, &assigned);
        if (oserr == OS_ENOENT) {
            return OS_EADDRNOTAVAIL;
        }
        if (oserr != OS_EOK) {
            ERROR("NET-TCP: looking up the address of a bind failed: %u", oserr);
            return oserr;
        }
    }
    return __BindRecord(tcp, ref->Slot, local, port);
}

oserr_t
NetTcpSocketListen(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ uint32_t                 backlog)
{
    static const NetAddress_t wildcard = { .Family = NET_FAMILY_IPV4 };
    NetTcpRecord_t*           record;
    oserr_t                   oserr;

    if (tcp == NULL || ref == NULL) {
        return OS_EINVALPARAMS;
    }
    if (tcp->State != NET_TCP_MODULE_RUNNING) {
        return OS_ENOTCONNECTED;
    }
    record = NetTcpResolveSocket(tcp, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }

    // A backlog of 0 still lets one connection wait, as in Linux, and none
    // may pass the limit of the module.
    if (backlog == 0) {
        backlog = 1;
    }
    if (backlog > tcp->Config.MaxBacklog) {
        backlog = tcp->Config.MaxBacklog;
    }

    if (record->OpenKind == NET_TCP_OPEN_LISTEN) {
        record->Backlog = backlog;
        return OS_EOK;
    }
    if (record->OpenKind != NET_TCP_OPEN_NONE) {
        return OS_EINVALPARAMS;
    }

    // A socket that listens without a bind gets the wildcard and an
    // ephemeral port, as in Linux.
    if (!NetPortRefIsValid(&record->Port)) {
        oserr = __BindRecord(tcp, ref->Slot, &wildcard, 0);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    record->OpenKind = NET_TCP_OPEN_LISTEN;
    record->State = NET_TCP_STATE_LISTEN;
    record->Backlog = backlog;
    return OS_EOK;
}

// Checks the address of a peer: a specified IPv4 address of one host.
static oserr_t
__CheckPeerAddress(
    _In_ const NetAddress_t* address)
{
    if (!NetAddressIsValid(address)) {
        return OS_EINVALPARAMS;
    }
    if (address->Family != NET_FAMILY_IPV4) {
        return OS_EAFNOSUPPORT;
    }
    if (!NetAddressIsUnicast(address)) {
        // Unspecified, multicast or the limited broadcast. A directed
        // broadcast is refused by the output engine.
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// The MSS to announce for a path: its effective MTU less the IPv4 and TCP
// headers (RFC 9293 section 3.7.1). There is no lower floor: netd does not
// put fragments together, so a peer must never send more than the path takes.
// Returns OS_EOK, or OS_EMSGSIZE when the path has no room for a byte of
// data.
static oserr_t
__LocalMss(
    _In_  const NetOutputChoice_t* choice,
    _Out_ uint16_t*                mssOut)
{
    uint32_t mss;

    if (choice->EffectiveMtu <= NET_TCP_IPV4_OVERHEAD) {
        return OS_EMSGSIZE;
    }
    mss = choice->EffectiveMtu - NET_TCP_IPV4_OVERHEAD;
    *mssOut = mss > UINT16_MAX ? UINT16_MAX : (uint16_t)mss;
    return OS_EOK;
}

uint16_t
NetTcpSendMss(
    _In_ NetTcp_t* tcp,
    _In_ uint16_t  peerMss,
    _In_ uint16_t  localMss)
{
    uint16_t mss = peerMss;

    // A tiny MSS would make the module send many tiny segments, so it is
    // raised as Linux raises it (tcp_min_snd_mss). The MSS this side
    // announced still wins, since the path takes no more.
    if (mss < tcp->Config.MinSendMss) {
        mss = tcp->Config.MinSendMss;
    }
    return mss < localMss ? mss : localMss;
}

// Chooses the source and path for a peer like the output engine does.
static oserr_t
__QueryPath(
    _In_  NetTcp_t*                tcp,
    _In_  const NetTcpRecord_t*    record,
    _In_  const NetAddress_t*      remote,
    _In_  uint64_t                 now,
    _Out_ NetOutputChoice_t*       choiceOut)
{
    NetOutputTarget_t target;

    memset(&target, 0, sizeof(target));
    target.Destination = *remote;
    target.Broadcast = NET_OUTPUT_BROADCAST_DENIED;
    if (NetPortRefIsValid(&record->Port) && !NetAddressIsUnspecified(&record->Tuple.LocalAddress)) {
        target.HasSource = true;
        target.Source = record->Tuple.LocalAddress;
    }
    return NetOutputQueryChoice(tcp->Services.Output, &target, now, choiceOut);
}

// Gives a record the CONNECTED entry of a connect: a bound record narrows its
// entry to the chosen source, an unbound one gets a new entry with an
// ephemeral port.
static oserr_t
__ConnectPort(
    _In_ NetTcp_t*           tcp,
    _In_ uint32_t            slot,
    _In_ const NetAddress_t* source,
    _In_ const NetAddress_t* remote,
    _In_ uint16_t            port)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    NetPortTuple_t  tuple;
    NetPortEntry_t  entry;
    oserr_t         oserr;

    if (NetPortRefIsValid(&record->Port)) {
        oserr = NetPortTableConnect(tcp->Ports, &record->Port, source, remote, port);
        if (oserr != OS_EOK) {
            return oserr;
        }
        oserr = NetPortTableGet(tcp->Ports, &record->Port, &entry);
        if (oserr != OS_EOK) {
            ERROR("NET-TCP: the port entry of a connect is gone: %u", oserr);
            return oserr;
        }
        record->Tuple = entry.Tuple;
        return OS_EOK;
    }

    memset(&tuple, 0, sizeof(tuple));
    tuple.LocalAddress = *source;
    tuple.RemoteAddress = *remote;
    tuple.RemotePort = port;
    oserr = NetPortTableAdd(tcp->Ports, NET_PORT_CONNECTED, &tuple, slot, &entry);
    if (oserr != OS_EOK) {
        return oserr;
    }
    record->Port = entry.Self;
    record->Tuple = entry.Tuple;
    return OS_EOK;
}

oserr_t
NetTcpSocketConnect(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ const NetAddress_t*      remote,
    _In_ uint16_t                 port,
    _In_ uint64_t                 now)
{
    NetOutputChoice_t choice;
    NetTcpRecord_t*   record;
    uint16_t          localMss;
    uint32_t          iss;
    oserr_t           oserr;

    if (tcp == NULL || ref == NULL || remote == NULL || port == 0) {
        return OS_EINVALPARAMS;
    }
    oserr = __CheckPeerAddress(remote);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (tcp->State != NET_TCP_MODULE_RUNNING) {
        return OS_ENOTCONNECTED;
    }
    record = NetTcpResolveSocket(tcp, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (record->OpenKind != NET_TCP_OPEN_NONE) {
        return OS_EISCONNECTED;
    }

    // Everything that can fail comes before the port entry changes, so a
    // failed connect leaves the socket as it was. The window of the SYN is
    // read first, since a broken buffer fails the connect.
    oserr = NetTcpStartReceiveWindow(tcp, record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __QueryPath(tcp, record, remote, now, &choice);
    if (oserr != OS_EOK) {
        // For example OS_ENETUNREACH without a route, or OS_EPERMISSIONS for
        // a directed broadcast.
        return oserr;
    }
    oserr = __LocalMss(&choice, &localMss);
    if (oserr != OS_EOK) {
        WARNING("NET-TCP: the path of a connect takes no data (MTU %u)", choice.EffectiveMtu);
        return oserr;
    }
    oserr = __ConnectPort(tcp, ref->Slot, &choice.Source, remote, port);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // RFC 9293 section 3.10.1: ISS is chosen, a SYN <SEQ=ISS> is sent,
    // SND.UNA = ISS, SND.NXT = ISS + 1 and the state is SYN-SENT.
    iss = NetTcpFirstSequence(tcp, &record->Tuple, now);
    record->OpenKind = NET_TCP_OPEN_ACTIVE;
    record->State = NET_TCP_STATE_SYN_SENT;
    record->LocalMss = localMss;
    record->SendMss = NetTcpSendMss(tcp, NET_TCP_DEFAULT_MSS, record->LocalMss);
    record->InitialSendSequence = iss;
    record->SendUnacknowledged = iss;
    record->SendNext = NetTcpSequenceAdd(iss, 1);
    tcp->Stats.ActiveOpens++;
    NetTcpSendSyn(tcp, ref->Slot, now);
    return OS_EOK;
}

oserr_t
NetTcpIncomingNext(
    _In_  NetTcp_t*                tcp,
    _In_  const NetTcpSocketRef_t* listener,
    _Out_ NetTcpIncoming_t*        incomingOut)
{
    NetTcpRecord_t* listenerRecord;
    NetTcpRecord_t* record;
    uint32_t        slot;

    if (tcp == NULL || listener == NULL || incomingOut == NULL) {
        return OS_EINVALPARAMS;
    }
    listenerRecord = NetTcpResolveSocket(tcp, listener);
    if (listenerRecord == NULL) {
        return OS_ENOENT;
    }
    if (listenerRecord->OpenKind != NET_TCP_OPEN_LISTEN) {
        return OS_EINVALPARAMS;
    }

    slot = listenerRecord->IncomingFirst;
    if (slot == NET_SLOT_NONE) {
        return OS_ENOENT;
    }
    record = &tcp->Records[slot];
    __UnlinkWaiting(tcp, listenerRecord, slot);
    record->SocketState = NET_TCP_SOCKET_OFFERED;
    incomingOut->Ref.Slot = slot;
    incomingOut->Ref.Generation = NetTcpGetGeneration(tcp, slot);
    incomingOut->Tuple = record->Tuple;
    return OS_EOK;
}

oserr_t
NetTcpIncomingOpen(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ const NetTcpHandlers_t*  handlers,
    _In_ uint64_t                 now)
{
    NetOutputChoice_t choice;
    NetTcpRecord_t*   record;
    uint16_t          localMss;
    uint32_t          iss;
    oserr_t           oserr;

    if (tcp == NULL || ref == NULL || handlers == NULL || !__HandlersAreValid(handlers)) {
        return OS_EINVALPARAMS;
    }
    if (tcp->State != NET_TCP_MODULE_RUNNING) {
        return OS_ENOTCONNECTED;
    }
    record = __ResolveRecord(tcp, ref);
    if (record == NULL) {
        // Reset by the peer, expired, or its listener closed.
        return OS_ENOENT;
    }
    if (record->SocketState != NET_TCP_SOCKET_OFFERED) {
        return OS_EINVALPARAMS;
    }

    // The window and the MSS of the SYN-ACK. A connection that fails here is
    // dropped, and the peer sends its SYN again.
    record->Handlers = *handlers;
    record->SocketState = NET_TCP_SOCKET_OPEN;
    oserr = NetTcpStartReceiveWindow(tcp, record);
    if (oserr != OS_EOK) {
        NetTcpFreeRecord(tcp, ref->Slot);
        return oserr;
    }
    oserr = __QueryPath(tcp, record, &record->Tuple.RemoteAddress, now, &choice);
    if (oserr != OS_EOK) {
        WARNING("NET-TCP: an incoming connection has no path back to its peer: %u", oserr);
        NetTcpFreeRecord(tcp, ref->Slot);
        return oserr;
    }
    oserr = __LocalMss(&choice, &localMss);
    if (oserr != OS_EOK) {
        WARNING("NET-TCP: the path of an incoming connection takes no data (MTU %u)", choice.EffectiveMtu);
        NetTcpFreeRecord(tcp, ref->Slot);
        return oserr;
    }

    // RFC 9293 section 3.10.7.2: ISS is chosen and a SYN-ACK
    // <SEQ=ISS><ACK=RCV.NXT> is sent, SND.NXT = ISS + 1 and SND.UNA = ISS.
    iss = NetTcpFirstSequence(tcp, &record->Tuple, now);
    record->LocalMss = localMss;
    record->SendMss = NetTcpSendMss(tcp, record->SendMss, record->LocalMss);
    record->InitialSendSequence = iss;
    record->SendUnacknowledged = iss;
    record->SendNext = NetTcpSequenceAdd(iss, 1);
    record->LifeDeadline = NET_TIME_NONE;
    NetTcpSendSyn(tcp, ref->Slot, now);
    return OS_EOK;
}

oserr_t
NetTcpIncomingRefuse(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref)
{
    NetTcpRecord_t* record;

    if (tcp == NULL || ref == NULL) {
        return OS_EINVALPARAMS;
    }
    record = __ResolveRecord(tcp, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (record->SocketState != NET_TCP_SOCKET_OFFERED) {
        return OS_EINVALPARAMS;
    }
    tcp->Stats.IncomingRefused++;
    NetTcpFreeRecord(tcp, ref->Slot);
    return OS_EOK;
}

oserr_t
NetTcpSocketReceiveCredit(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref)
{
    NetTcpRecord_t* record;

    if (tcp == NULL || ref == NULL) {
        return OS_EINVALPARAMS;
    }
    record = NetTcpResolveSocket(tcp, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (record->State == NET_TCP_STATE_CLOSED || record->State == NET_TCP_STATE_LISTEN ||
        record->State == NET_TCP_STATE_SYN_SENT) {
        return OS_ENOTCONNECTED;
    }
    if (tcp->State != NET_TCP_MODULE_RUNNING) {
        return OS_ENOTCONNECTED;
    }
    // The window is read at the end of the pass, which is free of the
    // layer, and a stronger acknowledgment need of the pass carries it too.
    NetTcpMarkPass(tcp, ref->Slot, NET_TCP_PASS_WINDOW);
    return OS_EOK;
}

oserr_t
NetTcpSocketSendReady(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref)
{
    NetTcpRecord_t* record;

    if (tcp == NULL || ref == NULL) {
        return OS_EINVALPARAMS;
    }
    record = NetTcpResolveSocket(tcp, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (record->State == NET_TCP_STATE_CLOSED || record->State == NET_TCP_STATE_LISTEN) {
        return OS_ENOTCONNECTED;
    }
    if (tcp->State != NET_TCP_MODULE_RUNNING) {
        return OS_ENOTCONNECTED;
    }
    if (record->SendEnd != NET_TCP_SEND_END_OPEN) {
        return OS_EPIPE;
    }
    // The send buffer is read at the end of the pass, which is free of the
    // layer. Before the handshake ended the output sends nothing, and
    // entering ESTABLISHED marks the record again.
    NetTcpMarkPass(tcp, ref->Slot, NET_TCP_PASS_SEND);
    return OS_EOK;
}

// Closes the send side of a synchronized record (RFC 9293 section 3.10.4).
// The FIN follows the last byte of the send buffer, and the end of the pass
// sends it. In SYN-RECEIVED it waits for the end of the handshake. A send
// side that is closed already is left as it is.
static void
__CloseSendSide(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (record->SendEnd != NET_TCP_SEND_END_OPEN) {
        return;
    }
    switch (record->State) {
        case NET_TCP_STATE_SYN_RECEIVED:
            record->SendEnd = NET_TCP_SEND_END_FIN_DUE;
            break;
        case NET_TCP_STATE_ESTABLISHED:
            record->SendEnd = NET_TCP_SEND_END_FIN_DUE;
            NetTcpEnterState(tcp, slot, NET_TCP_STATE_FIN_WAIT_1, now);
            NetTcpMarkPass(tcp, slot, NET_TCP_PASS_SEND);
            break;
        case NET_TCP_STATE_CLOSE_WAIT:
            record->SendEnd = NET_TCP_SEND_END_FIN_DUE;
            NetTcpEnterState(tcp, slot, NET_TCP_STATE_LAST_ACK, now);
            NetTcpMarkPass(tcp, slot, NET_TCP_PASS_SEND);
            break;
        default:
            break;
    }
}

oserr_t
NetTcpSocketShutdown(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ uint64_t                 now)
{
    NetTcpRecord_t* record;

    if (tcp == NULL || ref == NULL) {
        return OS_EINVALPARAMS;
    }
    record = NetTcpResolveSocket(tcp, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (record->State == NET_TCP_STATE_CLOSED || record->State == NET_TCP_STATE_LISTEN ||
        record->State == NET_TCP_STATE_SYN_SENT) {
        return OS_ENOTCONNECTED;
    }
    if (tcp->State != NET_TCP_MODULE_RUNNING) {
        return OS_ENOTCONNECTED;
    }
    __CloseSendSide(tcp, ref->Slot, now);
    return OS_EOK;
}

oserr_t
NetTcpSocketClose(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ enum NetTcpCloseMode     mode,
    _In_ uint64_t                 now)
{
    NetTcpRecord_t* record;

    if (tcp == NULL || ref == NULL || (mode != NET_TCP_CLOSE_ORDERLY && mode != NET_TCP_CLOSE_RESET)) {
        return OS_EINVALPARAMS;
    }
    record = NetTcpResolveSocket(tcp, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }

    // After quiesce nothing is sent any more, so the record simply ends.
    if (tcp->State != NET_TCP_MODULE_RUNNING) {
        NetTcpFreeRecord(tcp, ref->Slot);
        return OS_EOK;
    }

    switch (record->State) {
        case NET_TCP_STATE_LISTEN:
            __DropIncoming(tcp, ref->Slot);
            NetTcpFreeRecord(tcp, ref->Slot);
            return OS_EOK;
        case NET_TCP_STATE_CLOSED:
        case NET_TCP_STATE_SYN_SENT:
            // RFC 9293 section 3.10.4: in SYN-SENT the connection is deleted.
            // A SYN that waits for the link address still leaves, and the
            // answer of the peer gets a reset.
            NetTcpFreeRecord(tcp, ref->Slot);
            return OS_EOK;
        default:
            break;
    }

    if (mode == NET_TCP_CLOSE_RESET) {
        NetTcpSendRecordReset(tcp, ref->Slot, now);
        NetTcpFreeRecord(tcp, ref->Slot);
        return OS_EOK;
    }

    __CloseSendSide(tcp, ref->Slot, now);
    if (record->State == NET_TCP_STATE_FIN_WAIT_2 || record->State == NET_TCP_STATE_TIME_WAIT) {
        // The FIN was acknowledged already, so the record needs the socket
        // no more and lives on alone.
        memset(&record->Handlers, 0, sizeof(record->Handlers));
        record->SocketState = NET_TCP_SOCKET_DETACHED;
        if (record->State == NET_TCP_STATE_FIN_WAIT_2) {
            NetTcpSetLifeDeadline(tcp, ref->Slot, tcp->Config.FinWait2Nanoseconds, now);
        }
        return OS_EOK;
    }
    record->SocketState = NET_TCP_SOCKET_CLOSING;
    return OS_EINPROGRESS;
}

oserr_t
NetTcpSocketGetTuple(
    _In_  NetTcp_t*                tcp,
    _In_  const NetTcpSocketRef_t* ref,
    _Out_ NetPortTuple_t*          tupleOut)
{
    NetTcpRecord_t* record;

    if (tcp == NULL || ref == NULL || tupleOut == NULL) {
        return OS_EINVALPARAMS;
    }
    record = NetTcpResolveSocket(tcp, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    // The copy in the record stays after the entry is gone, and is zero
    // while the socket is unbound.
    *tupleOut = record->Tuple;
    return OS_EOK;
}

oserr_t
NetTcpSocketGetStatus(
    _In_  NetTcp_t*                tcp,
    _In_  const NetTcpSocketRef_t* ref,
    _Out_ enum NetTcpState*        stateOut,
    _Out_ oserr_t*                 errorOut)
{
    NetTcpRecord_t* record;

    if (tcp == NULL || ref == NULL || stateOut == NULL || errorOut == NULL) {
        return OS_EINVALPARAMS;
    }
    record = NetTcpResolveSocket(tcp, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    *stateOut = record->State;
    *errorOut = record->LastError;
    return OS_EOK;
}

/**
 * The module.
 */

// Refuses new sockets and segments from now on, and takes the timer entries
// out of the queue. Segments that wait for a link address end when ARP
// quiesces, and those in the adapter when it reports them. Records stay
// until the layer closes them or the stack is destroyed. See
// NetModule_t.Quiesce.
static void
__Quiesce(
    _In_ void* context)
{
    NetTcp_t* tcp = context;
    uint32_t  slot;

    tcp->State = NET_TCP_MODULE_QUIESCED;
    for (slot = 0; slot < tcp->Config.MaxSockets; slot++) {
        if (NetSlotTableIsUsed(&tcp->Slots, slot)) {
            NetTcpRemoveTimer(tcp, slot);
        }
    }
}

// Returns true once every segment that was sent has ended, since until then
// __OnSegmentCompleted can still be called. See NetModule_t.IsIdle.
static bool
__IsIdle(
    _In_ void* context)
{
    NetTcp_t* tcp = context;
    return tcp->SegmentsInFlight == 0;
}

static void
__Destroy(
    _In_ void* context)
{
    NetTcp_t* tcp = context;

    NetPortTableDestroy(tcp->Ports);
    NetSlotTableDestroy(&tcp->Slots);
    free(tcp);
}

// Allocates the tables of the module. On failure the caller frees the module
// with __Destroy, which takes tables that are only partly made.
static oserr_t
__CreateTables(
    _In_ NetTcp_t*             tcp,
    _In_ const NetTcpConfig_t* config)
{
    NetPortConfig_t ports = {
        .Name = "tcp",
        .Capacity = config->MaxSockets,
        .EphemeralFirst = config->EphemeralFirst,
        .EphemeralLast = config->EphemeralLast,
        .Random = tcp->Services.Random,
        .RandomContext = tcp->Services.CoreContext
    };
    oserr_t oserr;

    // The port table checks the capacity, the ephemeral range and the random
    // source.
    oserr = NetPortTableCreate(&ports, &tcp->Ports);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The slot table logs a failed allocation itself.
    oserr = NetSlotTableInit(&tcp->Slots, "tcp record", config->MaxSockets, sizeof(NetTcpRecord_t));
    if (oserr != OS_EOK) {
        return oserr;
    }
    tcp->Records = tcp->Slots.Records;
    return OS_EOK;
}

// Checks the settings that the tables do not check themselves.
static bool
__ConfigIsValid(
    _In_ const NetTcpConfig_t* config)
{
    return config->MaxSegmentsPerConnection != 0 && config->HopLimit != 0 &&
           config->MaxBacklog != 0 && config->RetransmitMinNanoseconds != 0 &&
           config->RetransmitMinNanoseconds <= config->RetransmitFirstNanoseconds &&
           config->RetransmitFirstNanoseconds <= config->RetransmitMaxNanoseconds &&
           config->RetransmitMinNanoseconds <= config->RetransmitFallbackNanoseconds &&
           config->RetransmitFallbackNanoseconds <= config->RetransmitMaxNanoseconds &&
           config->MinSendMss != 0 &&
           config->DelayedAckNanoseconds != 0 && config->TimeWaitNanoseconds != 0 &&
           config->FinWait2Nanoseconds != 0 && config->IncomingNanoseconds != 0 &&
           config->InitialWindowSegments != 0 && config->RepliesPerSecond != 0 &&
           config->RepliesPerSecond <= NET_NANOSECONDS_PER_SECOND && config->ReplyBurst != 0;
}

// Draws the SipHash key of the first sequence numbers, 32 bits at a time.
static void
__DrawSequenceKey(
    _In_ NetTcp_t* tcp)
{
    uint32_t value;
    uint32_t i;

    for (i = 0; i < NET_TCP_SEQUENCE_KEY_SIZE; i += sizeof(value)) {
        value = tcp->Services.Random(tcp->Services.CoreContext);
        memcpy(&tcp->SequenceKey[i], &value, sizeof(value));
    }
}

oserr_t
NetTcpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetIpv4_t*                 ipv4,
    _In_  const NetTcpConfig_t*      config,
    _Out_ NetTcp_t**                 tcpOut)
{
    NetModule_t module;
    NetTcp_t*   tcp;
    oserr_t     oserr;

    if (services == NULL || ipv4 == NULL || config == NULL || tcpOut == NULL || !__ConfigIsValid(config)) {
        return OS_EINVALPARAMS;
    }

    tcp = calloc(1, sizeof(NetTcp_t));
    if (tcp == NULL) {
        ERROR("NET-TCP: failed to allocate the TCP module");
        return OS_EOOM;
    }
    tcp->Services = *services;
    tcp->Config = *config;
    tcp->PassFirst = NET_SLOT_NONE;
    tcp->ReplyInterval = NET_NANOSECONDS_PER_SECOND / config->RepliesPerSecond;
    tcp->ReplyCapacity = tcp->ReplyInterval * config->ReplyBurst;
    tcp->ReplyCredit = tcp->ReplyCapacity;

    oserr = __CreateTables(tcp, config);
    if (oserr != OS_EOK) {
        __Destroy(tcp);
        return oserr;
    }
    // The port table refused a missing random source, so the key can be
    // drawn now.
    __DrawSequenceKey(tcp);

    // The module receives through IPv4, so it lists no EtherType. Its number
    // names it in the events of its timer entries.
    memset(&module, 0, sizeof(module));
    module.Name = "tcp";
    module.Context = tcp;
    module.OnTimer = NetTcpOnTimer;
    module.OnPassEnd = NetTcpOnPassEnd;
    module.Quiesce = __Quiesce;
    module.IsIdle = __IsIdle;
    module.Destroy = __Destroy;
    oserr = services->AddModule(services->CoreContext, &module, &tcp->ModuleNumber);
    if (oserr != OS_EOK) {
        // A refused module was not touched by the stack, so it is freed here.
        ERROR("NET-TCP: adding the TCP module to the stack failed: %u", oserr);
        __Destroy(tcp);
        return oserr;
    }

    // From here on the stack frees the module. A failure below is reported,
    // and the module stays with the stack.
    oserr = NetIpv4Register(ipv4, NET_IP_PROTOCOL_TCP, NetTcpReceive, tcp);
    if (oserr != OS_EOK) {
        ERROR("NET-TCP: registering the TCP handler with IPv4 failed: %u", oserr);
        return oserr;
    }
    *tcpOut = tcp;
    return OS_EOK;
}

void
NetTcpGetStats(
    _In_  NetTcp_t*      tcp,
    _Out_ NetTcpStats_t* statsOut)
{
    *statsOut = tcp->Stats;
    statsOut->Sockets = tcp->Slots.UsedCount;
    statsOut->SegmentsInFlight = tcp->SegmentsInFlight;
}
