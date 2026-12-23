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
 * TCP over IPv4 (RFC 9293).
 *
 * The module holds the TCP connections and listeners of the stack. Each one
 * is a record in a fixed table that NetTcpAdd sizes. The Internet socket
 * layer (api/inet/) opens a socket here with a table of functions, and TCP
 * calls those functions to reach the buffers of the socket and to report
 * what happened. TCP does not know the socket pipes. A socket is named by a
 * slot and a generation, so a reference to a socket that is gone is refused.
 * docs/tcp-design.md describes the design.
 *
 * Records: One record per connection and per listener. A record has one of
 * the eleven states of RFC 9293 (enum NetTcpState). It is also tied to the
 * layer in one of three ways: as an incoming connection that waits for the
 * layer, as a socket with functions, or as a record without a socket. The
 * last is a connection that the layer closed and that lives on by itself
 * until its FIN is acknowledged and through TIME-WAIT.
 *
 * Ports: Addresses and ports live in a port table (transport/ports.h). A
 * listener has a BOUND entry, an active open a CONNECTED entry and a
 * connection of a listener an ACCEPTED entry. A socket that connects or
 * listens without a bind gets the wildcard and an ephemeral port first.
 *
 * Receiving: IPv4 hands over every segment of protocol 6. A segment sent to a
 * broadcast address is dropped. The checksum uses the result of the adapter
 * when there is one. The port table then finds the connection by all four
 * values, or else a listener. A segment for no record is answered with a
 * reset, unless it is a reset itself. The steps of RFC 9293 section 3.10.7
 * follow in their order, with the rules of RFC 5961: a reset is obeyed only
 * at exactly the next expected sequence number, a reset elsewhere in the
 * window and a SYN on a synchronized connection get a challenge
 * acknowledgment, and an acknowledgment far outside what was sent is not
 * taken. Resets and challenge acknowledgments share one token bucket, so a
 * flood of segments cannot make the stack send without limit.
 *
 * The end of a pass: A received segment, a timer, a finished segment and the
 * calls NetTcpSocketSendReady, NetTcpSocketReceiveCredit, NetTcpSocketShutdown
 * and NetTcpSocketClose mark their connection instead of sending data or a
 * FIN themselves. At the end of the pass of the worker
 * (NetModule_t.OnPassEnd) every marked connection does its work once, in
 * this order: it reads the free room of its receive buffer, sends what its
 * send buffer and its windows allow, and then decides whether a plain
 * acknowledgment must go now or within the delayed acknowledgment time. So
 * the send buffer is read once per pass, and the calls of the layer never
 * touch the send buffer and never raise an event.
 *
 * Acknowledgments: All segments of one connection in one pass cost at most
 * one acknowledgment, and a data segment that carries the acknowledgment
 * saves the plain one. An acknowledgment goes at once after a segment
 * out of order, a segment that closes a gap, a FIN, or once more than one
 * full segment of text is not acknowledged yet. Otherwise it waits at most
 * DelayedAckNanoseconds.
 *
 * Sending: Every segment is one call of NetOutputSend (output/output.h), which
 * chooses the route and writes the IPv4 header. The call keeps the local
 * address of the connection (Target.HasSource), so a retry cannot change it.
 * The segment is written inside the call, with the acknowledgment number and
 * the window of that moment, and this module asks for the checksum. It keeps
 * nothing about the segment. While the link address of the next hop is not
 * known, the finished frame waits on the neighbor entry, and the connection
 * sends no more data until it has left or was dropped. Such a segment leaves
 * with the values it was built with, also when its connection has ended since.
 *
 * Options: The only option this module sends is the maximum segment size
 * (MSS), in SYN and SYN-ACK segments. The MSS it announces is the effective
 * MTU of the route less 40 bytes, read once when the connection is made
 * (NetOutputQueryChoice). There is no lower floor, because netd does not put
 * fragments together, and a path whose MTU leaves no room for data fails the
 * connection with OS_EMSGSIZE. A peer without the option is taken to accept
 * 536 bytes. The MSS this module sends with is the one of the peer, never
 * more than the one it announced and never less than MinSendMss.
 *
 * How received bytes move: Text inside the receive window is copied from
 * the received packet straight into the free room of the receive buffer, at
 * the place it will have (ReceiveSpans, counted from the end of the readable
 * bytes). Text at the next expected sequence number (RCV.NXT) is then made
 * readable with ReceiveCommit. Text further ahead is written the same way but
 * not made readable: the record keeps a list of the ranges it holds this way
 * (NET_TCP_MAX_HELD_RANGES of them), and makes them readable once the gap
 * before them closes. Nothing is copied twice and nothing is stored in this
 * module. Text before RCV.NXT and text past the window is cut off. A FIN is
 * taken once every byte before it is readable, also when it arrived ahead of
 * RCV.NXT, so PEER_CLOSED always comes after the last byte.
 *
 * Receive window: The window this module advertises is the free room that
 * ReceiveSpace reports, at most NET_TCP_MAX_WINDOW. Its right edge (RCV.NXT
 * plus the window) never moves left, and it moves right only in steps of a
 * full segment or half the buffer, whichever is smaller (RFC 9293 section
 * 3.8.6.2.2). The layer tells the module that the client read from the
 * receive buffer with NetTcpSocketReceiveCredit, and a window that grew by
 * such a step is then sent at the end of the pass.
 *
 * How sent bytes move: The send buffer of the socket holds the bytes the
 * client wrote, starting with the oldest byte the peer has not acknowledged
 * (SND.UNA). They stay there until the peer acknowledges them, and this
 * module keeps no copy. At the end of a pass the module asks SendLength how
 * many bytes the buffer holds and decides what to send (NetTcpOutput). For
 * each data segment it asks SendSpans for the place of its bytes, counted
 * from SND.UNA, right before it sends the segment. The bytes are copied from
 * those spans straight into the adapter slot inside NetOutputSend. If the
 * segment has to wait for a link address, they are copied into a packet block
 * instead, and once more into the adapter slot when the address is known. At
 * most one data segment of a connection waits that way. An acknowledgment of
 * new bytes gives their room back with SendConsume. A retransmission asks
 * SendSpans for the same bytes again.
 *
 * Send window: The module sends no more than the window of the peer and the
 * congestion window allow. A segment smaller than the MSS of the peer waits
 * while earlier bytes are not acknowledged (the Nagle algorithm, RFC 9293
 * section 3.7.4), and while it would fill less than half the largest window
 * of the peer (RFC 9293 section 3.8.6.2.1), unless it carries the FIN. A FIN
 * needs one sequence number of window like a byte. When the window of the
 * peer holds everything back and nothing is in flight, the persist timer
 * sends a probe: one byte past a window of zero, or what a small window
 * takes. When a window of zero opens, everything in flight is sent again at
 * once, since the peer had no room for it. At most MaxSegmentsPerConnection
 * data segments of one connection are on their way at once. A connection that
 * finds no room tries again when a segment of the module ends, or at its
 * retransmission deadline. When several wait, they take turns.
 *
 * Congestion: Reno with NewReno (RFC 5681, RFC 6582). The first congestion
 * window holds InitialWindowSegments segments (RFC 6928), or one segment
 * when the SYN or SYN-ACK had to be sent more than twice. The window grows
 * in slow start and in congestion avoidance, and falls to one segment when
 * the retransmission deadline fires. Three duplicate acknowledgments start a
 * fast retransmit and fast recovery, which lasts until everything that was
 * in flight when it started is acknowledged. A connection that sent no data
 * for longer than its retransmission time starts again from the first
 * window (RFC 5681 section 4.1).
 *
 * Opening: NetTcpSocketConnect sends a SYN and returns. The end of the
 * handshake comes later as an event: CONNECTED, or CONNECT_FAILED with its
 * status. A SYN to a listener takes a record and an ACCEPTED entry, and
 * nothing is answered yet. The listener gets the INCOMING event. The layer
 * takes the waiting connection with NetTcpIncomingNext, makes a socket for it
 * and then either opens it with NetTcpIncomingOpen, which sends the SYN-ACK,
 * or refuses it with NetTcpIncomingRefuse. A connection that the layer does
 * neither for is dropped after IncomingNanoseconds. A SYN beyond the backlog
 * of its listener, or without a free record, is dropped without an answer.
 *
 * Closing: NetTcpSocketShutdown asks for the FIN. It follows the last byte
 * of the send buffer and leaves at the end of the pass, or later when bytes
 * are still to be sent. NetTcpSocketClose gives the socket up. In an orderly
 * close the record goes on alone: it sends the rest of its bytes and its
 * FIN, keeps the functions of the socket until the FIN is acknowledged, then
 * reports RELEASED and stays through TIME-WAIT without them. Text that the
 * peer sends after the layer closed the socket has no reader, so it ends the
 * connection with a reset (RFC 1122 section 4.2.2.13). A close with reset
 * sends a reset and ends the connection at once.
 *
 * First sequence numbers: RFC 6528. A clock that advances every 4
 * microseconds, read from the time of the call, plus SipHash over the two
 * addresses and the two ports with a 128-bit key. The key is drawn once from
 * the random source of the stack (NetModuleServices_t.Random). The numbers
 * are only as hard to guess as that source (see runtime/random.h).
 *
 * Timers: A connection has three deadlines: retransmission, delayed
 * acknowledgment and life time (an incoming connection that waits for the
 * layer, FIN-WAIT-2 without a socket, TIME-WAIT). It has one entry in the
 * timer queue for as long as it exists, set to the earliest of them, or to a
 * time far ahead while none is set. The entry is taken when the record is,
 * so a full timer queue refuses a new socket and never stops a connection.
 * The retransmission time follows RFC 6298, with round trip samples from one
 * segment at a time and never from a segment that was sent again (Karn's
 * rule). When it fires, the oldest unacknowledged segment is sent again,
 * everything after it follows as the congestion window grows, and the time
 * doubles, up to RetransmitMaxNanoseconds. The same deadline is the persist
 * timer while the window of the peer holds everything back. A deadline that
 * fires against a window of zero sends a probe as well and counts no retry,
 * so a peer that keeps answering keeps the connection open. One that
 * answers nothing for longer than RetransmitMaxNanoseconds ends it with
 * OS_ETIMEOUT.
 *
 * Left out: urgent data (the urgent pointer is ignored), window scaling,
 * timestamps, SACK, TCP_NODELAY, keepalive, IPv6, and ICMP errors for a
 * connection.
 *
 * This is a protocol module of the stack (see core/module.h). Only the stack
 * worker may call these functions, and only from a work item of a pass, so
 * the end of that pass follows. The functions of a socket run on the worker
 * and must not block.
 */

#ifndef __NETD_TCP_TCP_H__
#define __NETD_TCP_TCP_H__

#include "../../core/module.h"
#include "../transport/ports.h"

typedef struct NetIpv4 NetIpv4_t;

// The TCP header without options: ports, sequence and acknowledgment
// numbers, data offset, flags, window, checksum and urgent pointer.
#define NET_TCP_HEADER_SIZE 20

// The most spans that SendSpans and ReceiveSpans hand back. Two spans cover a
// range that wraps around the end of a ring buffer.
#define NET_TCP_MAX_SPANS 2

// The largest window that fits the 16-bit window field. Without window
// scaling (RFC 7323) no larger window can be advertised.
#define NET_TCP_MAX_WINDOW 65535

/**
 * @brief Identifies one TCP socket or incoming connection. The generation
 * changes when the slot gets a new record, so a reference to a closed socket
 * is refused. A zero generation is invalid.
 */
typedef struct NetTcpSocketRef {
    uint32_t Slot;
    uint64_t Generation;
} NetTcpSocketRef_t;

/**
 * @brief One piece of a buffer of a socket: Length bytes at Data. Data may be
 * NULL when Length is zero. TCP only reads the spans of the send buffer and
 * only writes the spans of the receive buffer.
 */
typedef struct NetTcpSpan {
    void*    Data;
    uint32_t Length;
} NetTcpSpan_t;

/**
 * @brief The states of a connection (RFC 9293 section 3.3.2). A socket that
 * was opened and has not connected or listened is CLOSED. A connection that
 * ended is CLOSED again. An incoming connection that waits for the layer is
 * SYN_RECEIVED before its SYN-ACK was sent.
 */
enum NetTcpState {
    NET_TCP_STATE_CLOSED = 0,
    NET_TCP_STATE_LISTEN,
    NET_TCP_STATE_SYN_SENT,
    NET_TCP_STATE_SYN_RECEIVED,
    NET_TCP_STATE_ESTABLISHED,
    NET_TCP_STATE_FIN_WAIT_1,
    NET_TCP_STATE_FIN_WAIT_2,
    NET_TCP_STATE_CLOSE_WAIT,
    NET_TCP_STATE_CLOSING,
    NET_TCP_STATE_LAST_ACK,
    NET_TCP_STATE_TIME_WAIT
};

/**
 * @brief What an event reports to a socket.
 */
enum NetTcpEventKind {
    // The handshake of NetTcpSocketConnect finished. The connection is
    // ESTABLISHED. Status is OS_EOK.
    NET_TCP_EVENT_CONNECTED = 0,
    // NetTcpSocketConnect did not lead to a connection. Status is
    // OS_ECONNREFUSED for a reset from the peer, OS_EHOSTUNREACHABLE when
    // the retries ran out and the last SYN failed because the neighbor did
    // not answer, and OS_ETIMEOUT when the retries ran out otherwise. The
    // connection is CLOSED.
    NET_TCP_EVENT_CONNECT_FAILED,
    // A listener has a new connection that waits for the layer. The layer
    // takes it with NetTcpIncomingNext. One event comes for each connection.
    // Status is OS_EOK.
    NET_TCP_EVENT_INCOMING,
    // A connection that the layer opened with NetTcpIncomingOpen finished its
    // handshake. The connection is ESTABLISHED. Status is OS_EOK.
    NET_TCP_EVENT_ACCEPTABLE,
    // The peer sent its FIN, and every byte before it is readable in the
    // receive buffer. No more bytes come from the peer. Status is OS_EOK.
    NET_TCP_EVENT_PEER_CLOSED,
    // The connection ended with an error after it was ESTABLISHED, or while
    // an incoming connection that the layer opened was still in its
    // handshake. Status is OS_ECONNRESET for a reset from the peer,
    // OS_ETIMEOUT when the retransmissions ran out or the peer answered no
    // probe of a window of zero for RetransmitMaxNanoseconds, the error of a
    // function of the socket (see NetTcpHandlers_t), or OS_EPROTOCOL when
    // SendLength reported fewer bytes than were sent and not acknowledged,
    // or a buffer gave spans that cannot be. The connection is CLOSED and the
    // module calls no function of the socket again until the layer closes
    // it.
    NET_TCP_EVENT_ABORTED,
    // Only after NetTcpSocketClose returned OS_EINPROGRESS. The module calls
    // no function of the socket again, so the layer may free the context and
    // the buffers. Status is OS_EOK if the peer acknowledged the FIN, or the
    // error that ended the connection first: one of the statuses of ABORTED,
    // or OS_ECONNABORTED when the peer sent text that nobody can read any
    // more.
    NET_TCP_EVENT_RELEASED
};

/**
 * @brief One event for a socket. See enum NetTcpEventKind for the status of
 * each kind.
 */
typedef struct NetTcpEvent {
    enum NetTcpEventKind Kind;
    oserr_t              Status;
} NetTcpEvent_t;

/**
 * @brief Counts the bytes in the send buffer, sent or not. They start with the
 * oldest byte that the peer has not acknowledged yet. The module reads it
 * once for each connection it sends on, at the end of a pass. A count below
 * the bytes the module sent and the peer has not acknowledged cannot be, and
 * the module then resets the connection with OS_EPROTOCOL. Bytes that appear
 * after the FIN was sent are not sent.
 *
 * @param lengthOut Receives the number of bytes.
 * @return OS_EOK, or an error if the buffer is broken. The module then resets
 *         the connection and reports the error with NET_TCP_EVENT_ABORTED.
 */
typedef oserr_t (*NetTcpSendLength_t)(
    _In_  void*     context,
    _Out_ uint32_t* lengthOut);

/**
 * @brief Gives the place of bytes in the send buffer. Nothing is taken from
 * the buffer. The spans stay valid until the next call of a function of the
 * same socket. The module asks for the bytes of one segment right before it
 * sends the segment, and reads the spans only until NetOutputSend returns. A
 * retransmission asks again.
 *
 * @param offset       Where the bytes start, counted from the oldest byte that
 *                     the peer has not acknowledged.
 * @param length       Number of bytes. offset + length is at most what
 *                     SendLength reported.
 * @param spansOut     Receives up to NET_TCP_MAX_SPANS spans that together
 *                     hold exactly length bytes, in order.
 * @param spanCountOut Receives the number of spans.
 * @return OS_EOK, or an error if the buffer is broken or the range is not in
 *         it. The module then resets the connection.
 */
typedef oserr_t (*NetTcpSendSpans_t)(
    _In_  void*         context,
    _In_  uint32_t      offset,
    _In_  uint32_t      length,
    _Out_ NetTcpSpan_t* spansOut,
    _Out_ uint32_t*     spanCountOut);

/**
 * @brief Removes the oldest bytes from the send buffer, because the peer
 * acknowledged them. This gives their room back to the writer of the buffer.
 * Called once for each received acknowledgment of new bytes. The SYN and the
 * FIN take a sequence number each but no byte of the buffer, so they are
 * never counted here.
 *
 * @param length Number of bytes, nonzero. At most what SendLength reported.
 * @return OS_EOK, or an error if the buffer is broken. The module then resets
 *         the connection.
 */
typedef oserr_t (*NetTcpSendConsume_t)(
    _In_ void*    context,
    _In_ uint32_t length);

/**
 * @brief Counts the free room of the receive buffer. The module advertises it
 * as its window, at most NET_TCP_MAX_WINDOW, in the steps that tcp.h
 * describes under "Receive window". Bytes the module wrote out of order are
 * not readable, so they still count as free room. The value read when the
 * connection is opened (NetTcpSocketConnect or NetTcpIncomingOpen) is taken as
 * the size of the buffer, since the buffer is empty then.
 *
 * @param spaceOut Receives the number of bytes the buffer can still take.
 * @return OS_EOK, or an error if the buffer is broken. The module then resets
 *         the connection.
 */
typedef oserr_t (*NetTcpReceiveSpace_t)(
    _In_  void*     context,
    _Out_ uint32_t* spaceOut);

/**
 * @brief Gives the place of free room in the receive buffer, where received
 * bytes are copied to. Nothing becomes readable. The spans stay valid until
 * the next call of a function of the same socket. The module asks for the
 * text of one received segment, which lies inside the window it advertised,
 * and copies the text into the spans before it calls anything else.
 *
 * @param offset       Where the room starts, counted from the end of the
 *                     bytes that are readable now.
 * @param length       Number of bytes. offset + length is at most what
 *                     ReceiveSpace reported.
 * @param spansOut     Receives up to NET_TCP_MAX_SPANS spans that together
 *                     hold exactly length bytes, in order.
 * @param spanCountOut Receives the number of spans.
 * @return OS_EOK, or an error if the buffer is broken or the range is not in
 *         its free room. The module then resets the connection.
 */
typedef oserr_t (*NetTcpReceiveSpans_t)(
    _In_  void*         context,
    _In_  uint32_t      offset,
    _In_  uint32_t      length,
    _Out_ NetTcpSpan_t* spansOut,
    _Out_ uint32_t*     spanCountOut);

/**
 * @brief Makes the next bytes of the free room of the receive buffer
 * readable, because they are now in order. A reader that sleeps on the
 * buffer is woken. Called once for each received segment that moves RCV.NXT,
 * with its text and every held range that joins it.
 *
 * @param length Number of bytes, nonzero. At most what ReceiveSpace reported.
 * @return OS_EOK, or an error if the buffer is broken. The module then resets
 *         the connection.
 */
typedef oserr_t (*NetTcpReceiveCommit_t)(
    _In_ void*    context,
    _In_ uint32_t length);

/**
 * @brief Reports an event of the socket. Events come from received segments
 * and from timers, never from inside a call of this module.
 *
 * The function may call NetTcpSocketGetTuple, NetTcpSocketGetStatus and
 * NetTcpGetStats for any socket. For NET_TCP_EVENT_INCOMING it may also call
 * NetTcpIncomingNext on the listener and NetTcpIncomingRefuse on the
 * connection that it hands out. It must not call any other function of this
 * module. The layer does that work later, for example in an operation of the
 * socket.
 *
 * @param now   Time of the event, in monotonic nanoseconds.
 * @param event What happened.
 */
typedef void (*NetTcpOnEvent_t)(
    _In_ void*                context,
    _In_ uint64_t             now,
    _In_ const NetTcpEvent_t* event);

/**
 * @brief The functions of a socket. All seven are required and receive
 * Context. A listener only gets Event. The others are called for a
 * connection, from its open until the end of the connection, or until
 * NET_TCP_EVENT_RELEASED after a close.
 *
 * Where the module calls them: the calls of the layer only call ReceiveSpace
 * (NetTcpSocketConnect and NetTcpIncomingOpen) and never Event. SendLength
 * and SendSpans are called at the end of a pass. SendConsume, ReceiveSpans
 * and ReceiveCommit are called while a received segment is processed.
 * ReceiveSpace is also called at the end of a pass, before a segment is
 * sent. The output engine never calls a function of the socket.
 */
typedef struct NetTcpHandlers {
    void*                 Context;
    NetTcpSendLength_t    SendLength;
    NetTcpSendSpans_t     SendSpans;
    NetTcpSendConsume_t   SendConsume;
    NetTcpReceiveSpace_t  ReceiveSpace;
    NetTcpReceiveSpans_t  ReceiveSpans;
    NetTcpReceiveCommit_t ReceiveCommit;
    NetTcpOnEvent_t       Event;
} NetTcpHandlers_t;

/**
 * @brief How NetTcpSocketClose ends a connection.
 */
enum NetTcpCloseMode {
    // The FIN follows the bytes of the send buffer, and the record lives on
    // until the peer acknowledged it and through TIME-WAIT.
    NET_TCP_CLOSE_ORDERLY = 0,
    // A reset is sent to a synchronized peer, and the record ends at once.
    // The layer asks for it when the client closes with unread bytes.
    NET_TCP_CLOSE_RESET
};

/**
 * @brief A connection that waits for the layer, as NetTcpIncomingNext hands it
 * out.
 */
typedef struct NetTcpIncoming {
    // The reference of the connection, for NetTcpIncomingOpen or
    // NetTcpIncomingRefuse. After NetTcpIncomingOpen it names the socket.
    NetTcpSocketRef_t Ref;
    // LocalAddress and LocalPort are the address and port that the SYN was
    // sent to. RemoteAddress and RemotePort are the peer.
    NetPortTuple_t    Tuple;
} NetTcpIncoming_t;

/**
 * @brief Why a received segment was dropped. Each dropped segment is counted
 * for exactly one reason. A segment that a record processed is counted in
 * Accepted instead, also when it only led to an acknowledgment, and also when
 * some or all of its text was cut off or not kept. The counters of
 * NetTcpStats_t say what happened to the text.
 */
enum NetTcpDrop {
    // Shorter than the TCP header, or a data offset below 5 words or beyond
    // the IPv4 payload.
    NET_TCP_DROP_LENGTH = 0,
    NET_TCP_DROP_CHECKSUM,
    // Sent to a broadcast address. TCP talks to one host only.
    NET_TCP_DROP_BROADCAST,
    // No record has the destination port, or the record is gone. A reset
    // answers it unless it is a reset itself (subject to the rate limit).
    NET_TCP_DROP_NO_SOCKET,
    // Sent to a listener and not a SYN. A reset answers a segment with ACK.
    NET_TCP_DROP_LISTEN,
    // A SYN to a listener whose backlog is full. Nothing answers it.
    NET_TCP_DROP_BACKLOG,
    // A SYN to a listener while no record or port entry was free. Nothing
    // answers it.
    NET_TCP_DROP_NO_RECORD,
    // A segment for an incoming connection that has not sent its SYN-ACK
    // yet, other than its SYN again or a reset at the next expected sequence
    // number. Nothing answers it.
    NET_TCP_DROP_WAITING,
    // The sequence number is outside the receive window (RFC 9293 section
    // 3.10.7.4, first check). An acknowledgment answers it unless it is a
    // reset.
    NET_TCP_DROP_SEQUENCE,
    // A reset that is inside the window but not at the next expected
    // sequence number, or a SYN on a synchronized connection. A challenge
    // acknowledgment answers it (RFC 5961 sections 3 and 4).
    NET_TCP_DROP_CHALLENGED,
    // The acknowledgment number is not acceptable: in SYN-SENT or
    // SYN-RECEIVED a reset answers it, on a synchronized connection it lies
    // beyond what was sent or further back than the largest window of the
    // peer (RFC 5961 section 5) and a challenge acknowledgment answers it.
    NET_TCP_DROP_ACKNOWLEDGMENT,
    // A segment without ACK on a connection past SYN-SENT, or a segment in
    // SYN-SENT with neither SYN nor reset.
    NET_TCP_DROP_NO_ACK,
    // The stack failed to read a segment that it holds. This is a fault of
    // the stack itself, whatever the segment looks like, and is logged as an
    // error.
    NET_TCP_DROP_INTERNAL,
    NET_TCP_DROP_COUNT
};

/**
 * @brief Settings of the module. Times are in nanoseconds.
 */
typedef struct NetTcpConfig {
    // The most records that can exist at once: sockets of the layer,
    // incoming connections that wait for the layer and connections without a
    // socket. Each record has at most one entry in the port table, so this is
    // also the size of the port table. When a socket is opened or a SYN
    // reaches a listener and every record is in use, the record without a
    // socket in TIME-WAIT whose TIME-WAIT ends first is freed for it
    // (TimeWaitReclaimed). No other record is ever taken. Must be nonzero.
    uint32_t MaxSockets;
    // The most data segments (with text or a FIN) of one connection that are
    // on their way at once: in the adapter, or waiting for a link address.
    // Plain acknowledgments, SYNs and resets do not count. Keeping it below
    // the data frames the bridge takes from TCP for one interface leaves room
    // for a second connection. Must be nonzero.
    uint32_t MaxSegmentsPerConnection;
    // Ephemeral port range for the port table. See NetPortConfig_t for the
    // range rules.
    uint16_t EphemeralFirst;
    uint16_t EphemeralLast;
    // The time to live of the segments. Must be nonzero.
    uint8_t  HopLimit;
    // The largest backlog of a listener. A larger value given to
    // NetTcpSocketListen is lowered to it. Must be nonzero.
    uint32_t MaxBacklog;
    // The retransmission time before the first round trip was measured
    // (RFC 6298 section 2.1), and the shortest and longest it may become.
    // RetransmitMinNanoseconds must be nonzero and no larger than
    // RetransmitFirstNanoseconds, which must be no larger than
    // RetransmitMaxNanoseconds.
    uint64_t RetransmitFirstNanoseconds;
    uint64_t RetransmitMinNanoseconds;
    uint64_t RetransmitMaxNanoseconds;
    // The retransmission time a connection starts its data with when its
    // handshake gave no round trip sample, because the SYN or SYN-ACK was
    // sent again (RFC 6298 section 5.7, Linux TCP_TIMEOUT_FALLBACK). Must be
    // from RetransmitMinNanoseconds to RetransmitMaxNanoseconds.
    uint64_t RetransmitFallbackNanoseconds;
    // The longest an acknowledgment waits for more segments to join it. Must
    // be nonzero.
    uint64_t DelayedAckNanoseconds;
    // How often a SYN, a SYN-ACK and a segment of an established connection
    // (text or a FIN) are sent again before the connection fails. Window
    // probes do not count.
    uint32_t SynRetries;
    uint32_t SynAckRetries;
    uint32_t DataRetries;
    // How long a record stays in TIME-WAIT (twice the maximum segment
    // lifetime), and in FIN-WAIT-2 once the layer closed its socket. Both
    // must be nonzero.
    uint64_t TimeWaitNanoseconds;
    uint64_t FinWait2Nanoseconds;
    // How long an incoming connection waits for NetTcpIncomingOpen or
    // NetTcpIncomingRefuse before it is dropped. Must be nonzero.
    uint64_t IncomingNanoseconds;
    // The first congestion window, in segments of the send MSS (RFC 6928).
    // The window in bytes is this many segments, at most
    // max(2 segments, 14600 bytes) as RFC 6928 section 2 has it. It is set
    // when the connection reaches ESTABLISHED. Must be nonzero.
    uint32_t InitialWindowSegments;
    // The smallest MSS a peer may make this module send with. A smaller MSS
    // option is raised to it, as Linux does with tcp_min_snd_mss (48). It
    // keeps a peer from making the module send many tiny segments. Must be
    // nonzero.
    uint16_t MinSendMss;
    // The rate limit of resets and challenge acknowledgments, a token bucket.
    // One token is added every 1/RepliesPerSecond seconds, up to ReplyBurst
    // tokens, and each reset or challenge acknowledgment takes one. The
    // bucket starts full. RepliesPerSecond must be from 1 to 1000000000, and
    // ReplyBurst must be nonzero. A reset that the layer asked for with
    // NET_TCP_CLOSE_RESET is not limited.
    uint32_t RepliesPerSecond;
    uint32_t ReplyBurst;
} NetTcpConfig_t;

/**
 * @brief Counters. Received counts every segment IPv4 handed over, and equals
 * Accepted plus the sum of Dropped. SegmentsAccepted counts the segments the
 * output engine took, and each of those ends in SegmentsCompleted (it left) or
 * SegmentsFailed. Sockets and SegmentsInFlight are the numbers at the time of
 * the call.
 */
typedef struct NetTcpStats {
    uint64_t Received;
    uint64_t Accepted;
    uint64_t Dropped[NET_TCP_DROP_COUNT];
    // Segments whose option list ended early because an option had a bad
    // length. The options before it were used and the segment was processed.
    uint64_t BadOptions;
    // Segments whose text the module did not take at all: text on a SYN to a
    // listener (the connection has no buffer yet), and text in a state that
    // receives none (RFC 9293 section 3.10.7.4 ignores it in CLOSE-WAIT,
    // CLOSING, LAST-ACK and TIME-WAIT).
    uint64_t TextNotTaken;
    // Bytes of text written into receive buffers, and the part of them that
    // was written out of order. Bytes written again, because a segment came
    // twice, count each time.
    uint64_t BytesReceived;
    uint64_t BytesReceivedOutOfOrder;
    // Bytes of text that were cut off a segment because they lay before
    // RCV.NXT (sent twice) or past the right edge of the window.
    uint64_t BytesTrimmed;
    // Segments out of order whose range was kept, and those that were not:
    // the list of held ranges was full and the segment lay past all of them,
    // or a held range was forgotten to make room for a segment closer to
    // RCV.NXT. A range that was not kept is sent again by the peer.
    uint64_t OutOfOrderHeld;
    uint64_t OutOfOrderDropped;
    // Connections that the peer reset by sending text after the layer closed
    // the socket (RFC 1122 section 4.2.2.13).
    uint64_t TextAfterClose;
    // Acknowledgments asked for only because the client read and the receive
    // window grew by a step.
    uint64_t WindowUpdates;
    // Bytes of text sent for the first time, and bytes sent again by a
    // retransmission, a fast retransmit, a window probe or a window of zero
    // that opened.
    uint64_t BytesSent;
    uint64_t BytesResent;
    // Fast retransmits after three duplicate acknowledgments (RFC 5681
    // section 3.2), and segments sent again for a partial acknowledgment in
    // fast recovery (RFC 6582 section 3.2).
    uint64_t FastRetransmits;
    uint64_t PartialAckRetransmits;
    // Probes of the persist timer: one byte past a window of zero, or the
    // override of silly window avoidance into a small window.
    uint64_t WindowProbes;
    // Data segments that had to wait for a link address, whose text was copied
    // into a packet block, and the times a connection had bytes ready but found
    // no room.
    uint64_t DataSegmentsCopied;
    uint64_t SendsHeldBack;
    // SYNs sent by NetTcpSocketConnect, and SYNs that a listener took.
    uint64_t ActiveOpens;
    uint64_t PassiveOpens;
    // Incoming connections that the layer refused, and those it left waiting
    // until IncomingNanoseconds passed.
    uint64_t IncomingRefused;
    uint64_t IncomingExpired;
    // Records in TIME-WAIT without a socket that were freed early, because a
    // new record was needed and none was free.
    uint64_t TimeWaitReclaimed;
    // Connections that reached ESTABLISHED.
    uint64_t Established;
    // Resets from peers that the module obeyed.
    uint64_t ResetsReceived;
    // Resets and challenge acknowledgments that the output engine took, and
    // those that the rate limit kept back.
    uint64_t ResetsSent;
    uint64_t ChallengeAcks;
    uint64_t RepliesLimited;
    // Times the retransmission deadline fired and the oldest unacknowledged
    // SYN, SYN-ACK, text or FIN was sent again, and connections that failed
    // because the retries ran out, or because the peer answered nothing for
    // RetransmitMaxNanoseconds while its window was zero.
    uint64_t Retransmissions;
    uint64_t RetriesExhausted;
    uint64_t SegmentsAccepted;
    // Segments that the output engine refused, for want of room or with an
    // error.
    uint64_t SegmentsRefused;
    uint64_t SegmentsCompleted;
    uint64_t SegmentsFailed;
    uint32_t Sockets;
    uint32_t SegmentsInFlight;
} NetTcpStats_t;

typedef struct NetTcp NetTcp_t;

/**
 * @brief Creates the module, adds it to the stack and registers it for TCP
 * with the IPv4 module. Draws the key of the first sequence numbers from
 * services->Random.
 *
 * @param services What the stack offers (see NetCoreGetServices).
 * @param ipv4     The IPv4 module that hands over the segments.
 * @param config   Settings. The module keeps a copy.
 * @param tcpOut   Receives the module. The stack frees it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a setting out of
 *         its range, OS_EOOM, the error of AddModule, or OS_EEXISTS if TCP
 *         already has a handler. After an error the stack must be destroyed,
 *         because it may already hold the module.
 */
__EXTERN oserr_t
NetTcpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetIpv4_t*                 ipv4,
    _In_  const NetTcpConfig_t*      config,
    _Out_ NetTcp_t**                 tcpOut);

/**
 * @brief Opens a socket. It is CLOSED, not bound and not connected.
 *
 * @param handlers The functions of the socket. The module keeps a copy.
 * @param refOut   Receives the reference of the socket.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or function,
 *         OS_ENOTCONNECTED after the module was quiesced, or OS_EBUSY if
 *         MaxSockets records exist and none can be freed, or the timer queue
 *         has no room for the entry of the record.
 */
__EXTERN oserr_t
NetTcpSocketOpen(
    _In_  NetTcp_t*               tcp,
    _In_  const NetTcpHandlers_t* handlers,
    _Out_ NetTcpSocketRef_t*      refOut);

/**
 * @brief Binds a socket to a local address and port.
 *
 * @param local The wildcard 0.0.0.0, or an IPv4 address assigned to an
 *              interface of this host.
 * @param port  The local port, or 0 for an ephemeral port.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, a malformed address
 *         or a socket that is already bound or was used to connect or
 *         listen, OS_EAFNOSUPPORT for a non-IPv4 address, OS_ENOENT for a
 *         stale reference, OS_EADDRNOTAVAIL for an address not assigned to
 *         this host, OS_ENOTCONNECTED after quiesce, or an error from
 *         NetPortTableAdd: OS_EADDRINUSE if the port or all ephemeral ports
 *         are in use, or OS_EBUSY if the port table is full.
 */
__EXTERN oserr_t
NetTcpSocketBind(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ const NetAddress_t*      local,
    _In_ uint16_t                 port);

/**
 * @brief Makes a socket a listener (LISTEN). A socket that is not bound is
 * bound to the wildcard and an ephemeral port first. Calling it again on a
 * listener only changes the backlog.
 *
 * @param backlog The most connections of the listener that may wait for the
 *                layer or be in their handshake at once. 0 counts as 1, and a
 *                value above MaxBacklog is lowered to it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a socket that was
 *         used to connect, OS_ENOENT for a stale reference, OS_ENOTCONNECTED
 *         after quiesce, or the error of the implicit bind.
 */
__EXTERN oserr_t
NetTcpSocketListen(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ uint32_t                 backlog);

/**
 * @brief Starts a connection to a peer (active open). The source address is
 * chosen like the output engine chooses it for the peer, and kept. A socket
 * that is not bound gets a CONNECTED entry with an ephemeral port. A bound
 * socket keeps its port, and a wildcard address is narrowed to the chosen
 * source. The call returns once the SYN was handed to the output engine, or
 * could not be and waits for its retransmission time. The end of the
 * handshake comes as NET_TCP_EVENT_CONNECTED or NET_TCP_EVENT_CONNECT_FAILED.
 * The free room that ReceiveSpace reports now is the window of the SYN and
 * is kept as the size of the receive buffer, so the buffer must be empty.
 *
 * @param remote Address of the peer. A specified IPv4 unicast address.
 * @param port   Port of the peer. Must be nonzero.
 * @param now    Time of the call, in monotonic nanoseconds.
 * @return OS_EOK when the handshake started, OS_EINVALPARAMS for a missing
 *         argument, a malformed, unspecified or limited broadcast address or
 *         a zero port, OS_EPERMISSIONS for a directed broadcast address,
 *         OS_EAFNOSUPPORT for an address that is not IPv4, OS_ENOENT
 *         for a stale reference, OS_ENOTCONNECTED after quiesce,
 *         OS_EISCONNECTED for a socket that already connected or listens,
 *         the error of NetOutputQueryChoice if no source can be chosen (for
 *         example OS_ENETUNREACH without a route), OS_EMSGSIZE for a path
 *         whose MTU leaves no room for data, the error of the port
 *         table (OS_EADDRINUSE, OS_EBUSY), or the error of ReceiveSpace. The
 *         socket is unchanged on failure.
 */
__EXTERN oserr_t
NetTcpSocketConnect(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ const NetAddress_t*      remote,
    _In_ uint16_t                 port,
    _In_ uint64_t                 now);

/**
 * @brief Takes the oldest connection of a listener that waits for the layer
 * and was not handed out yet. From then on it waits for NetTcpIncomingOpen
 * or NetTcpIncomingRefuse, and is dropped if neither comes within
 * IncomingNanoseconds of its SYN.
 *
 * @param listener    The listening socket.
 * @param incomingOut Receives the connection.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a socket that is
 *         not a listener, OS_ENOENT for a stale reference or when no
 *         connection waits.
 */
__EXTERN oserr_t
NetTcpIncomingNext(
    _In_  NetTcp_t*                tcp,
    _In_  const NetTcpSocketRef_t* listener,
    _Out_ NetTcpIncoming_t*        incomingOut);

/**
 * @brief Gives a connection that NetTcpIncomingNext handed out its functions
 * and sends the SYN-ACK. The reference names the socket from then on. The end
 * of the handshake comes as NET_TCP_EVENT_ACCEPTABLE, or as
 * NET_TCP_EVENT_ABORTED when it fails. As for NetTcpSocketConnect, the free
 * room that ReceiveSpace reports now is kept as the size of the receive
 * buffer, so the buffer must be empty.
 *
 * @param ref      The connection from NetTcpIncomingNext.
 * @param handlers The functions of the socket. The module keeps a copy.
 * @param now      Time of the call, in monotonic nanoseconds.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or function or a
 *         connection that was not handed out, OS_ENOENT for a stale
 *         reference (the connection was reset, expired or its listener
 *         closed), OS_ENOTCONNECTED after quiesce, or the error of
 *         ReceiveSpace or of NetOutputQueryChoice (no path back to the
 *         peer), or OS_EMSGSIZE for a path whose MTU leaves no room for
 *         data. After any of these errors the connection is gone.
 */
__EXTERN oserr_t
NetTcpIncomingOpen(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ const NetTcpHandlers_t*  handlers,
    _In_ uint64_t                 now);

/**
 * @brief Drops a connection that NetTcpIncomingNext handed out. Nothing is
 * sent, so the peer sends its SYN again later, like for a full backlog.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a connection that
 *         was not handed out, or OS_ENOENT for a stale reference.
 */
__EXTERN oserr_t
NetTcpIncomingRefuse(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref);

/**
 * @brief Tells the module that the client added bytes to the send buffer of a
 * socket. The layer calls it once for each wake of the socket (IOSETOUT), not
 * once for each write. The call sends nothing and calls no function of the
 * socket. It marks the connection, and the end of the pass reads SendLength
 * and sends what the windows allow. Before the handshake ended nothing is
 * sent, and the bytes leave at the end of the pass in which the connection
 * becomes ESTABLISHED.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_ENOENT for a
 *         stale reference, OS_ENOTCONNECTED for a socket that is CLOSED or
 *         LISTEN, or after quiesce, or OS_EPIPE for a socket whose send side
 *         is closed already.
 */
__EXTERN oserr_t
NetTcpSocketSendReady(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref);

/**
 * @brief Tells the module that the client read from the receive buffer of a
 * socket, so its free room grew. The layer calls it when the client crossed
 * the credit threshold (design section 7). The call calls no function of the
 * socket. It marks the connection, and the end of the pass reads
 * ReceiveSpace and sends a window update when the right edge of the window
 * can move by a full segment or half the buffer.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_ENOENT for a
 *         stale reference, or OS_ENOTCONNECTED for a socket that is CLOSED,
 *         LISTEN or SYN_SENT, or after quiesce.
 */
__EXTERN oserr_t
NetTcpSocketReceiveCredit(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref);

/**
 * @brief Closes the send side of a connection: the FIN follows the bytes of
 * the send buffer. ESTABLISHED goes to FIN_WAIT_1, and CLOSE_WAIT goes to
 * LAST_ACK. In SYN_RECEIVED the FIN waits until the handshake ended, and the
 * connection then goes to FIN_WAIT_1 (RFC 9293 section 3.10.4). A send side
 * that is closed already is left as it is.
 *
 * The call sends nothing and calls no function of the socket. It marks the
 * connection, and the end of the pass sends what is left in the send buffer
 * and then the FIN, as the windows allow. The layer must keep the client from
 * adding bytes from now on. Bytes that still appear before the FIN leaves are
 * sent before it.
 *
 * @param now Time of the call, in monotonic nanoseconds.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_ENOENT for a
 *         stale reference, or OS_ENOTCONNECTED for a socket that is CLOSED,
 *         LISTEN or SYN_SENT, or after quiesce.
 */
__EXTERN oserr_t
NetTcpSocketShutdown(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ uint64_t                 now);

/**
 * @brief Gives a socket up. Its reference becomes stale at once.
 *
 * A socket in CLOSED or SYN_SENT ends without sending anything. A SYN that
 * waits for a link address still leaves once the address is known, and the
 * answer of the peer gets a reset. A listener also drops its connections that
 * wait for the layer. Connections that the layer opened already are sockets of
 * their own and stay. For any other state,
 * NET_TCP_CLOSE_ORDERLY closes the send side as NetTcpSocketShutdown does if
 * it is still open. The record keeps the functions of the socket while it
 * sends the rest of the send buffer and the FIN, and lives on without the
 * socket once the FIN is acknowledged and through TIME-WAIT. Text that the
 * peer sends from then on cannot be read, and resets the connection.
 * NET_TCP_CLOSE_RESET sends a reset to the synchronized peer and ends the
 * record at once.
 *
 * The call never calls Event. Its result says when the layer may free the
 * context and buffers of the socket.
 *
 * @param mode How the connection ends.
 * @param now  Time of the call, in monotonic nanoseconds.
 * @return OS_EOK if the module calls no function of the socket again,
 *         OS_EINPROGRESS if it still needs them until NET_TCP_EVENT_RELEASED,
 *         OS_EINVALPARAMS for a missing argument or an unknown mode, or
 *         OS_ENOENT for a stale reference.
 */
__EXTERN oserr_t
NetTcpSocketClose(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref,
    _In_ enum NetTcpCloseMode     mode,
    _In_ uint64_t                 now);

/**
 * @brief Copies the local and remote addresses and ports of a socket.
 * LocalAddress has family NET_FAMILY_NONE while unbound, and RemoteAddress has
 * family NET_FAMILY_NONE until a connection has a peer. A connection that
 * ended keeps the values it had.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         stale reference.
 */
__EXTERN oserr_t
NetTcpSocketGetTuple(
    _In_  NetTcp_t*                tcp,
    _In_  const NetTcpSocketRef_t* ref,
    _Out_ NetPortTuple_t*          tupleOut);

/**
 * @brief Copies the state of a socket and the error that ended its
 * connection. Reading the error does not clear it.
 *
 * @param stateOut Receives the state.
 * @param errorOut Receives OS_EOK, or the status of the CONNECT_FAILED or
 *                 ABORTED event of the socket.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         stale reference.
 */
__EXTERN oserr_t
NetTcpSocketGetStatus(
    _In_  NetTcp_t*                tcp,
    _In_  const NetTcpSocketRef_t* ref,
    _Out_ enum NetTcpState*        stateOut,
    _Out_ oserr_t*                 errorOut);

/**
 * @brief Copies out the counters of the module.
 */
__EXTERN void
NetTcpGetStats(
    _In_  NetTcp_t*      tcp,
    _Out_ NetTcpStats_t* statsOut);

#endif //!__NETD_TCP_TCP_H__
