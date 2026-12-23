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
 * Stream sockets of the Internet socket layer. Everything here runs on the
 * stack worker.
 *
 * A stream socket is a TCP socket (protocols/tcp/tcp.h) on the two pipes of an
 * Internet socket. The pipes are the buffers of the connection, so no byte is
 * stored in the layer or in TCP. TCP reaches them through the functions in this
 * file. The context of each of them is the socket record.
 *
 * Sending. The bytes of the client stay in the send pipe until the peer
 * acknowledges them. TCP looks at them with SendSpans, as often as it has to
 * send them, and SendConsume then gives their room back to the client.
 *
 * Receiving. ReceiveSpans gives the place of free room in the receive pipe, and
 * TCP copies the received bytes there, also when bytes before them are still
 * missing. ReceiveCommit makes the bytes readable once they are in order.
 *
 * Trust. The client can change the shared header of a pipe. Each function first
 * compares the capacity in it with the one netd gave the pipe. It then checks
 * that libds moved or found as many bytes as TCP asked for, because TCP never
 * asks for more than the pipe showed before. On a mismatch the pipes are not
 * used again. The function returns OS_EPROTOCOL, and TCP resets the connection.
 *
 * The end of a connection. When the peer closed its side, the receive pipe is
 * ended after its last byte. When an error ended the connection, both pipes are
 * ended. streambuffer_end only uses the options and the wait words of the
 * header, so it is safe on a broken pipe as well.
 *
 * Shutdown. The client can close each direction by itself. The send pipe is
 * ended for writers, and TCP sends the end of the stream after the bytes that
 * are left in it. The receive pipe is ended for readers. Bytes that arrive
 * after that are still written into its free room, since TCP has no other place
 * for them, but they never become readable. The room stays free, so the next
 * bytes are written over them and the peer can go on sending.
 *
 * Incoming connections. TCP reports a connection of a listener before it
 * answers the peer. The layer takes it from TCP at once and puts it into a
 * socket record for the caller (see inet-private.h). TCP gets the pipes when
 * the caller opened the socket, and only then answers. The end of the handshake
 * is the result of the new socket.
 *
 * TCP calls Event from received segments and timers, never from inside a call
 * of the layer. An event may not close its TCP socket. A socket whose
 * connection failed therefore keeps its TCP socket until the client closes.
 */

#include "inet-private.h"
#include <ddk/utils.h>
#include <string.h>

/**
 * The pipes as the buffers of TCP. See tcp.h for what each function must do.
 */

// Copies the spans of a pipe into the spans of TCP. count is 0 when the pipe
// does not have the bytes or the room that TCP asked for, which means that its
// shared indices were changed. missing says for the log which of the two it is.
static oserr_t
__TakeSpans(
    _In_  NetInetRecord_t*           record,
    _In_  const char*                missing,
    _In_  const streambuffer_span_t* spans,
    _In_  int                        count,
    _Out_ NetTcpSpan_t*              spansOut,
    _Out_ uint32_t*                  spanCountOut)
{
    int i;

    if (count == 0) {
        NetInetBreakPipes(record->Inet, record, missing);
        return OS_EPROTOCOL;
    }
    for (i = 0; i < count; i++) {
        spansOut[i].Data = spans[i].data;
        spansOut[i].Length = (uint32_t)spans[i].length;
    }
    *spanCountOut = (uint32_t)count;
    return OS_EOK;
}

static oserr_t
__SendLength(
    _In_  void*     context,
    _Out_ uint32_t* lengthOut)
{
    NetInetRecord_t* record = context;
    size_t           length;

    if (!NetInetPipeIsUsable(record->Inet, record, &record->Send)) {
        return OS_EPROTOCOL;
    }
    streambuffer_get_bytes_available_in(record->Send.Stream, &length);
    *lengthOut = (uint32_t)length;
    return OS_EOK;
}

static oserr_t
__SendSpans(
    _In_  void*         context,
    _In_  uint32_t      offset,
    _In_  uint32_t      length,
    _Out_ NetTcpSpan_t* spansOut,
    _Out_ uint32_t*     spanCountOut)
{
    NetInetRecord_t*    record = context;
    streambuffer_span_t spans[2];
    int                 count;

    if (!NetInetPipeIsUsable(record->Inet, record, &record->Send)) {
        return OS_EPROTOCOL;
    }
    count = streambuffer_stream_peek_spans(record->Send.Stream, offset, length, spans);
    return __TakeSpans(record, "less than it held before", spans, count, spansOut, spanCountOut);
}

static oserr_t
__SendConsume(
    _In_ void*    context,
    _In_ uint32_t length)
{
    NetInetRecord_t* record = context;

    if (!NetInetPipeIsUsable(record->Inet, record, &record->Send)) {
        return OS_EPROTOCOL;
    }
    // This wakes a client that sleeps because the pipe was full.
    if (streambuffer_stream_consume(record->Send.Stream, length) != length) {
        NetInetBreakPipes(record->Inet, record, "less than it held before");
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

static oserr_t
__ReceiveSpace(
    _In_  void*     context,
    _Out_ uint32_t* spaceOut)
{
    NetInetRecord_t* record = context;
    size_t           space;

    if (!NetInetPipeIsUsable(record->Inet, record, &record->Receive)) {
        return OS_EPROTOCOL;
    }
    streambuffer_get_bytes_available_out(record->Receive.Stream, &space);
    *spaceOut = (uint32_t)space;
    return OS_EOK;
}

static oserr_t
__ReceiveSpans(
    _In_  void*         context,
    _In_  uint32_t      offset,
    _In_  uint32_t      length,
    _Out_ NetTcpSpan_t* spansOut,
    _Out_ uint32_t*     spanCountOut)
{
    NetInetRecord_t*    record = context;
    streambuffer_span_t spans[2];
    int                 count;

    if (!NetInetPipeIsUsable(record->Inet, record, &record->Receive)) {
        return OS_EPROTOCOL;
    }
    count = streambuffer_stream_reserve_spans(record->Receive.Stream, offset, length, spans);
    return __TakeSpans(record, "less room than it had before", spans, count, spansOut, spanCountOut);
}

static oserr_t
__ReceiveCommit(
    _In_ void*    context,
    _In_ uint32_t length)
{
    NetInetRecord_t* record = context;
    NetInet_t*       inet = record->Inet;

    if (!NetInetPipeIsUsable(inet, record, &record->Receive)) {
        return OS_EPROTOCOL;
    }
    if (record->Stream.Receive == NET_INET_STREAM_RECEIVE_DISCARD) {
        inet->Stats.StreamBytesDiscarded += length;
        return OS_EOK;
    }
    // This wakes a client that sleeps in a read of the pipe.
    if (streambuffer_stream_commit(record->Receive.Stream, length) != length) {
        NetInetBreakPipes(inet, record, "less room than it had before");
        return OS_EPROTOCOL;
    }
    // A client that waits in an I/O set hears of all bytes of the pass at once,
    // at the end of the pass.
    inet->NotifyMask |= NetInetBit((uint32_t)(record - inet->Records));
    return OS_EOK;
}

/**
 * Events of TCP.
 */

static void
__Notify(
    _In_ NetInetRecord_t*  record,
    _In_ enum NetInetEvent event)
{
    NetInet_t* inet = record->Inet;

    if (inet->Hooks.Notify != NULL) {
        inet->Hooks.Notify(inet->Hooks.Context, record->Key, event);
    }
}

// Publishes the addresses of the TCP socket. TCP knows the peer from the start
// of a connect on and keeps it after an error, but only a socket with a
// connection has a peer for the client.
static void
__PublishAddresses(
    _In_ NetInetRecord_t* record)
{
    NetInet_t*     inet = record->Inet;
    NetPortTuple_t tuple;
    oserr_t        oserr;

    oserr = NetTcpSocketGetTuple(inet->Tcp, &record->Stream.Socket, &tuple);
    if (oserr != OS_EOK) {
        // The TCP socket exists in every state that publishes, so this is a
        // defect.
        ERROR("NET-INET: reading the addresses of stream socket %u failed: %u",
              (uint32_t)(record - inet->Records), oserr);
        return;
    }
    if (record->Stream.State != NET_INET_STREAM_CONNECTED) {
        memset(&tuple.RemoteAddress, 0, sizeof(tuple.RemoteAddress));
        tuple.RemotePort = 0;
    }
    NetInetStoreAddresses(record, &tuple);
}

// Ends both pipes of a connection that failed. Every client that sleeps on
// them wakes up. A reader still gets the bytes that are left.
static void
__EndPipes(
    _In_ NetInetRecord_t* record)
{
    streambuffer_end(record->Receive.Stream);
    streambuffer_end(record->Send.Stream);
}

// An error ended the connection. The error is stored before the pipes are
// ended, so a client that sees the end always finds the error.
static void
__OnAborted(
    _In_ NetInetRecord_t* record,
    _In_ oserr_t          status)
{
    record->Inet->Stats.StreamAborted++;
    record->Stream.State = NET_INET_STREAM_FAILED;
    __PublishAddresses(record);
    atomic_store(&record->LastError, status);
    __EndPipes(record);
    __Notify(record, NET_INET_EVENT_ENDED);
}

// A connection reached a listener. It is taken from TCP inside the event, since
// only the worker may do that, and waits in a record for the caller. Without a
// free record it is refused, and the peer tries again.
static void
__OnIncoming(
    _In_ NetInetRecord_t* listener)
{
    NetInet_t*       inet = listener->Inet;
    uint32_t         slot = (uint32_t)(listener - inet->Records);
    NetInetRecord_t* record;
    NetTcpIncoming_t incoming;
    oserr_t          oserr;

    oserr = NetTcpIncomingNext(inet->Tcp, &listener->Stream.Socket, &incoming);
    if (oserr != OS_EOK) {
        // One event comes for each connection, so this is a defect.
        ERROR("NET-INET: taking a connection of listener %u failed: %u", slot, oserr);
        return;
    }

    record = NetInetTakeIncomingRecord(inet);
    if (record == NULL) {
        inet->Stats.StreamIncomingRefused++;
        oserr = NetTcpIncomingRefuse(inet->Tcp, &incoming.Ref);
        if (oserr != OS_EOK) {
            ERROR("NET-INET: refusing a connection of listener %u failed: %u", slot, oserr);
        }
        return;
    }
    record->Stream.State = NET_INET_STREAM_INCOMING;
    record->Stream.Socket = incoming.Ref;
    NetInetStoreAddresses(record, &incoming.Tuple);
    atomic_store_explicit(
        &record->Listener,
        NetInetPackListener(slot, atomic_load_explicit(&listener->Generation, memory_order_relaxed)),
        memory_order_relaxed
    );
    // The record is the caller's to take from here on.
    atomic_store_explicit(&record->State, NET_INET_RECORD_INCOMING, memory_order_release);
    inet->Stats.StreamIncoming++;
    __Notify(listener, NET_INET_EVENT_INCOMING);
}

// The handshake of an incoming connection failed. The client never got the
// socket, so the status is only the result for the socket manager.
static void
__FailIncoming(
    _In_ NetInetRecord_t* record,
    _In_ oserr_t          status)
{
    record->Stream.State = NET_INET_STREAM_FAILED;
    atomic_store_explicit(&record->PublishedPeer, 0, memory_order_release);
    __EndPipes(record);
    NetInetDeliverResult(record->Inet, record, status, NET_INET_EVENT_ACCEPTABLE);
}

// See NetTcpOnEvent_t.
static void
__OnTcpEvent(
    _In_ void*                context,
    _In_ uint64_t             now,
    _In_ const NetTcpEvent_t* event)
{
    NetInetRecord_t* record = context;
    NetInet_t*       inet = record->Inet;

    switch (event->Kind) {
        case NET_TCP_EVENT_CONNECTED:
            record->Stream.State = NET_INET_STREAM_CONNECTED;
            __PublishAddresses(record);
            NetInetDeliverResult(inet, record, OS_EOK, NET_INET_EVENT_RESULT);
            break;
        case NET_TCP_EVENT_CONNECT_FAILED:
            // The client gets the status as the result of its connect, so it
            // is not stored for SO_ERROR as well.
            record->Stream.State = NET_INET_STREAM_FAILED;
            __EndPipes(record);
            NetInetDeliverResult(inet, record, event->Status, NET_INET_EVENT_RESULT);
            break;
        case NET_TCP_EVENT_INCOMING:
            __OnIncoming(record);
            break;
        case NET_TCP_EVENT_ACCEPTABLE:
            // The addresses were published with the record.
            record->Stream.State = NET_INET_STREAM_CONNECTED;
            NetInetDeliverResult(inet, record, OS_EOK, NET_INET_EVENT_ACCEPTABLE);
            break;
        case NET_TCP_EVENT_PEER_CLOSED:
            // TCP made every byte before the FIN readable already.
            streambuffer_end(record->Receive.Stream);
            __Notify(record, NET_INET_EVENT_ENDED);
            break;
        case NET_TCP_EVENT_ABORTED:
            if (record->Stream.State == NET_INET_STREAM_ACCEPTING) {
                __FailIncoming(record, event->Status);
            } else {
                __OnAborted(record, event->Status);
            }
            break;
        case NET_TCP_EVENT_RELEASED:
            if (event->Status != OS_EOK) {
                TRACE("NET-INET: the connection of closed socket %llu ended with %u",
                      (unsigned long long)record->Key, event->Status);
            }
            NetInetFreeRecord(inet, record);
            break;
        default:
            ERROR("NET-INET: stream socket %u got the unexpected event %u",
                  (uint32_t)(record - inet->Records), (uint32_t)event->Kind);
            break;
    }
}

/**
 * Bind, connect and listen.
 */

// Fills in the functions that a TCP socket gets for a record.
static void
__FillHandlers(
    _In_  NetInetRecord_t*  record,
    _Out_ NetTcpHandlers_t* handlersOut)
{
    *handlersOut = (NetTcpHandlers_t) {
        .Context = record,
        .SendLength = __SendLength,
        .SendSpans = __SendSpans,
        .SendConsume = __SendConsume,
        .ReceiveSpace = __ReceiveSpace,
        .ReceiveSpans = __ReceiveSpans,
        .ReceiveCommit = __ReceiveCommit,
        .Event = __OnTcpEvent
    };
}

// Opens the TCP socket of a socket if it has none yet. Returns OS_EOK, or the
// error of NetTcpSocketOpen.
static oserr_t
__EnsureTcpSocket(
    _In_ NetInetRecord_t* record)
{
    NetInet_t*       inet = record->Inet;
    NetTcpHandlers_t handlers;
    oserr_t          oserr;

    if (record->Stream.State != NET_INET_STREAM_NONE) {
        return OS_EOK;
    }
    __FillHandlers(record, &handlers);
    oserr = NetTcpSocketOpen(inet->Tcp, &handlers, &record->Stream.Socket);
    if (oserr != OS_EOK) {
        // OS_EBUSY when connections without a socket use up the records of TCP.
        WARNING("NET-INET: opening the TCP socket of socket %u failed: %u",
                (uint32_t)(record - inet->Records), oserr);
        return oserr;
    }
    record->Stream.State = NET_INET_STREAM_IDLE;
    return OS_EOK;
}

oserr_t
NetInetStreamStart(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now)
{
    const NetInetRequest_t* request = &record->Request;
    oserr_t                 oserr;

    // The pipes of a failed connection are ended, so the socket cannot be used
    // for another one.
    if (record->Stream.State == NET_INET_STREAM_FAILED) {
        return OS_EINVALPARAMS;
    }
    oserr = __EnsureTcpSocket(record);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (request->Type == NET_INET_REQUEST_BIND) {
        oserr = NetTcpSocketBind(inet->Tcp, &record->Stream.Socket, &request->Address, request->Port);
        if (oserr == OS_EOK) {
            __PublishAddresses(record);
        }
        return oserr;
    }

    if (request->Type == NET_INET_REQUEST_LISTEN) {
        oserr = NetTcpSocketListen(inet->Tcp, &record->Stream.Socket, request->Backlog);
        if (oserr == OS_EOK) {
            record->Stream.State = NET_INET_STREAM_LISTENING;
            __PublishAddresses(record);
        }
        return oserr;
    }

    // A connect that TCP refuses leaves the socket as it was. Otherwise TCP
    // reports the end of the handshake with an event, which never comes before
    // this function returned.
    oserr = NetTcpSocketConnect(inet->Tcp, &record->Stream.Socket, &request->Address, request->Port, now);
    if (oserr != OS_EOK) {
        return oserr;
    }
    record->Stream.State = NET_INET_STREAM_CONNECTING;
    __PublishAddresses(record);
    return OS_EINPROGRESS;
}

/**
 * Incoming connections on the worker.
 */

// Gives TCP the pipes of an incoming connection, which answers the peer. After
// an error TCP has no connection any more, for example because the peer gave up
// or the listener closed while the caller made the pipes.
static void
__OpenIncoming(
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now)
{
    NetTcpHandlers_t handlers;
    oserr_t          oserr;

    __FillHandlers(record, &handlers);
    oserr = NetTcpIncomingOpen(record->Inet->Tcp, &record->Stream.Socket, &handlers, now);
    if (oserr != OS_EOK) {
        memset(&record->Stream.Socket, 0, sizeof(record->Stream.Socket));
        __FailIncoming(record, oserr);
        return;
    }
    record->Stream.State = NET_INET_STREAM_ACCEPTING;
}

// Drops an incoming connection in TCP that did not get its pipes. OS_ENOENT is
// a connection that TCP lost before.
static void
__RefuseTcpConnection(
    _In_ NetInetRecord_t* record)
{
    NetInet_t* inet = record->Inet;
    oserr_t    oserr;

    oserr = NetTcpIncomingRefuse(inet->Tcp, &record->Stream.Socket);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        ERROR("NET-INET: refusing the connection of socket %u failed: %u",
              (uint32_t)(record - inet->Records), oserr);
    }
}

void
NetInetStreamRefuse(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record)
{
    __RefuseTcpConnection(record);
    NetInetReturnRecord(inet, record);
}

// Frees the connections of a closed listener that the caller did not take. TCP
// dropped them with its listener. The exchange fails for a record that the
// caller takes at this moment. The caller opens or refuses it then.
static void
__ReturnIncoming(
    _In_ NetInetRecord_t* listener)
{
    NetInet_t*       inet = listener->Inet;
    uint64_t         wanted = NetInetPackListener(
        (uint32_t)(listener - inet->Records),
        atomic_load_explicit(&listener->Generation, memory_order_relaxed)
    );
    NetInetRecord_t* record;
    uint32_t         i;
    int              expected;

    for (i = 0; i < inet->Config.MaxSockets; i++) {
        record = &inet->Records[i];
        expected = NET_INET_RECORD_INCOMING;
        if (atomic_load_explicit(&record->State, memory_order_acquire) == NET_INET_RECORD_INCOMING &&
            atomic_load_explicit(&record->Listener, memory_order_relaxed) == wanted &&
            atomic_compare_exchange_strong(&record->State, &expected, NET_INET_RECORD_OPENING)) {
            NetInetReturnRecord(inet, record);
        }
    }
}

/**
 * Sending, credit, shutdown and closing.
 */

void
NetInetStreamCredit(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record)
{
    oserr_t oserr;

    if (record->Stream.State != NET_INET_STREAM_CONNECTED) {
        return;
    }
    // TCP looks at the room at the end of the pass, and only tells the peer
    // when it is worth a segment. OS_ENOTCONNECTED is a connection that ended
    // in both directions, or a stack that shuts down.
    oserr = NetTcpSocketReceiveCredit(inet->Tcp, &record->Stream.Socket);
    if (oserr != OS_EOK && oserr != OS_ENOTCONNECTED) {
        ERROR("NET-INET: the credit of stream socket %u failed: %u", (uint32_t)(record - inet->Records), oserr);
    }
}

// Closes the send side of a connection. The pipe is ended first, so no writer
// starts to add bytes once TCP knows that the end of the stream is due. TCP
// reads what is left in the pipe at the end of the pass.
static void
__ShutdownSend(
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now)
{
    NetInet_t* inet = record->Inet;
    oserr_t    oserr;

    streambuffer_end(record->Send.Stream);
    // OS_ENOTCONNECTED as in NetInetStreamCredit.
    oserr = NetTcpSocketShutdown(inet->Tcp, &record->Stream.Socket, now);
    if (oserr != OS_EOK && oserr != OS_ENOTCONNECTED) {
        ERROR("NET-INET: the shutdown of stream socket %u failed: %u", (uint32_t)(record - inet->Records), oserr);
    }
}

// Closes the receive side of a connection. The peer is not told. A second
// shutdown changes nothing and reports nothing.
static void
__ShutdownReceive(
    _In_ NetInetRecord_t* record)
{
    if (record->Stream.Receive == NET_INET_STREAM_RECEIVE_DISCARD) {
        return;
    }
    record->Stream.Receive = NET_INET_STREAM_RECEIVE_DISCARD;
    streambuffer_end(record->Receive.Stream);
    __Notify(record, NET_INET_EVENT_ENDED);
}

// Takes the directions that the client asked to close and closes them. An error
// may have ended the connection since the client asked. Both pipes are ended
// then, and nothing is left to do.
static void
__RunShutdown(
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now)
{
    int directions;

    // The mark of the socket was taken before this, so a relaxed load sees the
    // bits that were set for it.
    if (atomic_load_explicit(&record->ShutdownRequests, memory_order_relaxed) == 0) {
        return;
    }
    directions = atomic_exchange(&record->ShutdownRequests, 0);
    if (record->Stream.State != NET_INET_STREAM_CONNECTED &&
        record->Stream.State != NET_INET_STREAM_ACCEPTING) {
        return;
    }
    if ((directions & NET_INET_SHUTDOWN_SEND) != 0) {
        __ShutdownSend(record, now);
    }
    if ((directions & NET_INET_SHUTDOWN_RECEIVE) != 0) {
        __ShutdownReceive(record);
    }
}

// Tells TCP that the send pipe has bytes. TCP reads the pipe at the end of the
// pass. Before the handshake ended there is nothing to tell, since TCP looks at
// the pipe by itself when it ended.
static void
__SendReady(
    _In_ NetInetRecord_t* record)
{
    NetInet_t* inet = record->Inet;
    oserr_t    oserr;

    if (record->Stream.State != NET_INET_STREAM_CONNECTED) {
        return;
    }
    // OS_ENOTCONNECTED is a connection that ended in both directions, or a
    // stack that shuts down. OS_EPIPE is a send side that was shut down.
    oserr = NetTcpSocketSendReady(inet->Tcp, &record->Stream.Socket);
    if (oserr != OS_EOK && oserr != OS_ENOTCONNECTED && oserr != OS_EPIPE) {
        ERROR("NET-INET: sending from stream socket %u failed: %u", (uint32_t)(record - inet->Records), oserr);
    }
}

// Chooses how the connection of a closed socket ends. Bytes that the client
// never read are lost, and a reset tells the peer so, as in Linux
// (__tcp_close). TCP cannot send the rest of a broken pipe. A connect whose
// handshake has not ended is given up, so the peer is reset if it was heard
// already.
static enum NetTcpCloseMode
__CloseMode(
    _In_ NetInetRecord_t* record)
{
    size_t unread;

    if (record->Stream.State == NET_INET_STREAM_CONNECTING) {
        return NET_TCP_CLOSE_RESET;
    }
    if (!NetInetPipeIsUsable(record->Inet, record, &record->Receive) ||
        !NetInetPipeIsUsable(record->Inet, record, &record->Send)) {
        return NET_TCP_CLOSE_RESET;
    }
    streambuffer_get_bytes_available_in(record->Receive.Stream, &unread);
    return unread != 0 ? NET_TCP_CLOSE_RESET : NET_TCP_CLOSE_ORDERLY;
}

void
NetInetStreamClose(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now)
{
    enum NetTcpCloseMode mode;
    oserr_t              oserr;

    // A late bit can find a socket whose TCP socket is closed already.
    if (record->Stream.State == NET_INET_STREAM_DRAINING) {
        return;
    }
    if (record->Stream.State == NET_INET_STREAM_INCOMING) {
        __RefuseTcpConnection(record);
        record->Stream.State = NET_INET_STREAM_NONE;
    }
    if (record->Stream.State != NET_INET_STREAM_NONE && record->Stream.Socket.Generation != 0) {
        mode = __CloseMode(record);
        if (mode == NET_TCP_CLOSE_RESET && record->Stream.State == NET_INET_STREAM_CONNECTED) {
            inet->Stats.StreamClosedWithReset++;
        }
        oserr = NetTcpSocketClose(inet->Tcp, &record->Stream.Socket, mode, now);
        if (oserr == OS_EINPROGRESS) {
            record->Stream.State = NET_INET_STREAM_DRAINING;
            return;
        }
        if (oserr != OS_EOK) {
            ERROR("NET-INET: closing the TCP socket of socket %u failed: %u",
                  (uint32_t)(record - inet->Records), oserr);
        }
        if (record->Stream.State == NET_INET_STREAM_LISTENING) {
            __ReturnIncoming(record);
        }
        record->Stream.State = NET_INET_STREAM_NONE;
    }
    NetInetFreeRecord(inet, record);
}

void
NetInetStreamServe(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now)
{
    if (record->Stream.State == NET_INET_STREAM_INCOMING) {
        __OpenIncoming(record, now);
    }
    __RunShutdown(record, now);
    __SendReady(record);
}

void
NetInetStreamQuiesce(
    _In_ NetInet_t* inet)
{
    NetInetRecord_t* record;
    uint32_t         i;

    for (i = 0; i < inet->Config.MaxSockets; i++) {
        record = &inet->Records[i];
        if (atomic_load_explicit(&record->State, memory_order_acquire) == NET_INET_RECORD_CLOSING &&
            record->Stream.State == NET_INET_STREAM_DRAINING) {
            NetInetFreeRecord(inet, record);
        }
    }
}
