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
 * Private TCP records, segment values and constants, plus the functions that
 * the TCP source files call across each other:
 *   tcp.c        the module, the records, the port table, the socket calls
 *   input.c      a received segment, the steps of RFC 9293 section 3.10.7,
 *                text into the receive buffer
 *   output.c     building and sending segments, text from the send buffer,
 *                acknowledgments, resets, the work of the end of a pass
 *   timer.c      the deadlines of a record and its one timer queue entry,
 *                retransmission and the persist timer
 *   congestion.c the congestion window, Reno and NewReno (RFC 5681,
 *                RFC 6582)
 *   assembly.c   the list of byte ranges held ahead of RCV.NXT
 *   options.c    reading and writing header options
 */

#ifndef __NETD_TCP_TCP_PRIVATE_H__
#define __NETD_TCP_TCP_PRIVATE_H__

#include "tcp.h"
#include "sequence.h"
#include "../ipv4/ipv4.h"
#include "../../base/util/slot.h"

// Byte offsets of fields in the TCP header (RFC 9293 section 3.1). The data
// offset is the high four bits of its byte and counts 32-bit words.
#define NET_TCP_OFFSET_SOURCE_PORT      0
#define NET_TCP_OFFSET_DESTINATION_PORT 2
#define NET_TCP_OFFSET_SEQUENCE         4
#define NET_TCP_OFFSET_ACKNOWLEDGMENT   8
#define NET_TCP_OFFSET_DATA_OFFSET      12
#define NET_TCP_OFFSET_FLAGS            13
#define NET_TCP_OFFSET_WINDOW           14
#define NET_TCP_OFFSET_CHECKSUM         16
#define NET_TCP_OFFSET_URGENT           18

// The bits of the flags byte. ECE and CWR (0x40 and 0x80) are ignored, since
// ECN is not used.
#define NET_TCP_FLAG_FIN 0x01
#define NET_TCP_FLAG_SYN 0x02
#define NET_TCP_FLAG_RST 0x04
#define NET_TCP_FLAG_PSH 0x08
#define NET_TCP_FLAG_ACK 0x10
#define NET_TCP_FLAG_URG 0x20

// The data offset is four bits wide, so a header holds at most 15 words.
#define NET_TCP_MAX_HEADER_SIZE 60

// Option kinds (RFC 9293 section 3.2). End of list and no-operation are one
// byte long. Every other option has a length byte that counts the kind and
// length bytes too, so a length below 2 is invalid.
#define NET_TCP_OPTION_END 0
#define NET_TCP_OPTION_NOP 1
#define NET_TCP_OPTION_MSS 2
// The MSS option: kind, length and a 16-bit value.
#define NET_TCP_OPTION_MSS_SIZE 4

// The header of a SYN or SYN-ACK: the plain header and the MSS option.
#define NET_TCP_SYN_HEADER_SIZE (NET_TCP_HEADER_SIZE + NET_TCP_OPTION_MSS_SIZE)

// The MSS of a peer that sent no MSS option (RFC 9293 section 3.7.1, RFC
// 6691): 576 bytes of IPv4 datagram less the 40 bytes of IPv4 and TCP header.
#define NET_TCP_DEFAULT_MSS 536

// What an IPv4 header and a TCP header without options take from the MTU.
// The MSS announced in a SYN is the effective MTU less this.
#define NET_TCP_IPV4_OVERHEAD 40

// The clock of the first sequence numbers advances once every 4 microseconds
// (RFC 6528 section 3, which keeps the clock of RFC 793).
#define NET_TCP_SEQUENCE_CLOCK_NANOSECONDS 4000ULL

// The SipHash key of the first sequence numbers: 128 bits.
#define NET_TCP_SEQUENCE_KEY_SIZE 16

// The Kind of the one timer queue event of a record (NetTimerEvent_t). The
// event names the record by slot and generation. Which deadline is due is
// read from the record when the event fires.
#define NET_TCP_TIMER_RECORD 0

// Where the timer queue entry of a record waits while none of its deadlines
// is set. The queue does not take NET_TIME_NONE, and this time is never
// reached.
#define NET_TCP_TIMER_PARKED (NET_TIME_NONE - 1)

// The most byte ranges a record holds ahead of RCV.NXT (design section 1).
// Each range is one or more segments out of order that joined. Eight cover a
// few losses inside one window of 64 KiB. NetTcpHeldInsert says what happens
// when the list is full.
#define NET_TCP_MAX_HELD_RANGES 8

// Receiver silly window avoidance as a divisor (RFC 9293 section 3.8.6.2.2):
// the right edge of the window moves only in steps of a full segment or half
// the receive buffer, whichever is smaller (Fr = 1/2).
#define NET_TCP_RECEIVE_WINDOW_DIVISOR 2

// RFC 6928 section 2: the first congestion window is at most
// max(2 * MSS, 14600) bytes, however many segments InitialWindowSegments
// allows.
#define NET_TCP_INITIAL_WINDOW_LIMIT 14600

// The slow start threshold of a new connection. RFC 5681 section 3.1 allows
// it to be arbitrarily high, and Linux uses 0x7FFFFFFF
// (TCP_INFINITE_SSTHRESH).
#define NET_TCP_INITIAL_SLOW_START_THRESHOLD 0x7FFFFFFFU

// The third duplicate acknowledgment in a row starts a fast retransmit (RFC
// 5681 section 3.2).
#define NET_TCP_DUPLICATE_ACK_THRESHOLD 3

// Sender silly window avoidance as a divisor (RFC 9293 section 3.8.6.2.1): a
// segment smaller than the MSS also leaves when it fills half the largest
// window the peer offered (Fs = 1/2).
#define NET_TCP_SEND_WINDOW_DIVISOR 2

// The largest congestion window. It lies far above any window the peer can
// offer without window scaling, so it never limits the sending. It only
// keeps the window from running over while it grows without bytes to send.
#define NET_TCP_MAX_CONGESTION_WINDOW (16U * NET_TCP_MAX_WINDOW)

// The bits of NetTcpRecord_t.PassWork: what the end of the pass does for a
// record (NetTcpOnPassEnd). A record is on the pass list of the module while
// any bit is set.
//   NET_TCP_PASS_ACK_DELAYED  acknowledge within DelayedAckNanoseconds
//   NET_TCP_PASS_ACK_NOW      acknowledge at the end of this pass
//   NET_TCP_PASS_WINDOW       the client read from the receive buffer: send
//                             an acknowledgment if the right edge of the
//                             window moves, unless one is delayed already,
//                             which carries the new window when it goes
//   NET_TCP_PASS_SEND         run NetTcpOutput: new bytes, an acknowledgment,
//                             a data segment that left, a retransmission
//                             deadline, a shutdown or close, the end of the
//                             handshake, a place that became free
//   NET_TCP_PASS_PROBE        the persist timer fired: run NetTcpSendProbe
//                             instead of NetTcpOutput
#define NET_TCP_PASS_ACK_DELAYED 0x1U
#define NET_TCP_PASS_ACK_NOW     0x2U
#define NET_TCP_PASS_WINDOW      0x4U
#define NET_TCP_PASS_SEND        0x8U
#define NET_TCP_PASS_PROBE       0x10U

/**
 * @brief Controls whether the module accepts new work. Quiescing moves the
 * module permanently to NET_TCP_MODULE_QUIESCED.
 */
enum NetTcpModuleState {
    NET_TCP_MODULE_RUNNING = 0,
    NET_TCP_MODULE_QUIESCED
};

/**
 * @brief How a record is tied to the layer. This is separate from the state
 * of RFC 9293 (enum NetTcpState), which says where the connection is.
 */
enum NetTcpSocketState {
    // The slot holds no record.
    NET_TCP_SOCKET_FREE = 0,
    // A connection that a listener took from a SYN. It waits for the layer
    // and NetTcpIncomingNext has not handed it out. It is on the list of
    // waiting connections of its listener. Nothing was sent to the peer.
    NET_TCP_SOCKET_WAITING,
    // Like WAITING, but NetTcpIncomingNext handed it out. It waits for
    // NetTcpIncomingOpen or NetTcpIncomingRefuse.
    NET_TCP_SOCKET_OFFERED,
    // A socket of the layer with its functions. Only OPEN records resolve
    // from a reference of the layer, apart from OFFERED ones for the two
    // incoming calls.
    NET_TCP_SOCKET_OPEN,
    // The layer closed the socket, but the record still needs its functions
    // until its FIN is acknowledged. NET_TCP_EVENT_RELEASED ends this. Text
    // from the peer has no reader now and resets the connection.
    NET_TCP_SOCKET_CLOSING,
    // The record has no socket and lives on alone, in FIN-WAIT-2, CLOSING,
    // LAST-ACK or TIME-WAIT. It calls no function of a socket.
    NET_TCP_SOCKET_DETACHED
};

/**
 * @brief How a record came to leave CLOSED for the first time. A socket is
 * used for one connection or one listener only, so Connect and Listen refuse
 * a socket whose kind is set already. The kind also decides what a reset in
 * SYN-RECEIVED does (RFC 9293 section 3.10.7.4).
 */
enum NetTcpOpenKind {
    // Opened and not used yet.
    NET_TCP_OPEN_NONE = 0,
    // NetTcpSocketConnect. Simultaneous open also goes through SYN-RECEIVED.
    NET_TCP_OPEN_ACTIVE,
    // A connection that a listener took from a SYN.
    NET_TCP_OPEN_PASSIVE,
    // NetTcpSocketListen.
    NET_TCP_OPEN_LISTEN
};

/**
 * @brief Where the FIN of the send side is. The state of RFC 9293 says if the
 * FIN was acknowledged.
 */
enum NetTcpSendEnd {
    // The send side is open.
    NET_TCP_SEND_END_OPEN = 0,
    // Shutdown or close asked for the FIN. It follows the last byte of the
    // send buffer, and leaves with that byte or after it. FinSequence is not
    // set yet.
    NET_TCP_SEND_END_FIN_DUE,
    // The FIN was handed to the output engine once. FinSequence holds its
    // sequence number and SendNext is past it. Bytes that appear in the send
    // buffer after this are never sent.
    NET_TCP_SEND_END_FIN_SENT
};

/**
 * @brief What the retransmission deadline of a record is for. Only one of
 * the two can run, so they share the deadline and the timer entry (design
 * section 4, "Timers").
 */
enum NetTcpRetransmit {
    // Sequence numbers in flight wait for their acknowledgment, or a send
    // that was held back waits to try again (enum NetTcpSendBlock). When it
    // fires, the oldest unacknowledged segment is sent again (RFC 6298
    // section 5), or the send is tried again when nothing is in flight.
    NET_TCP_RETRANSMIT_SEGMENTS = 0,
    // The persist timer: the window of the peer is zero, or too small to
    // send into by silly window avoidance, while bytes or the FIN wait.
    // When it fires, NetTcpSendProbe sends one probe (RFC 9293 section
    // 3.8.6.1). A deadline for segments in flight that fires against a
    // window of zero becomes this too, so those retransmissions are probes
    // as well. The deadline is only of this kind while SendWindow is zero, or
    // while nothing is in flight and silly window avoidance holds the bytes.
    NET_TCP_RETRANSMIT_PERSIST
};

/**
 * @brief Where the congestion control of a record is (RFC 5681, RFC 6582).
 */
enum NetTcpRecovery {
    // Slow start or congestion avoidance, by the congestion window and the
    // slow start threshold.
    NET_TCP_RECOVERY_NONE = 0,
    // Fast recovery after a fast retransmit, until an acknowledgment covers
    // RecoveryPoint (RFC 6582 section 3.2).
    NET_TCP_RECOVERY_FAST,
    // The retransmission deadline fired. Everything that was in flight is
    // sent again from SND.UNA in slow start, until an acknowledgment covers
    // RecoveryPoint. Duplicate acknowledgments start no fast retransmit
    // then.
    NET_TCP_RECOVERY_TIMEOUT
};

/**
 * @brief Why the last NetTcpOutput or NetTcpSendProbe of a record stopped
 * while the windows and the Nagle rule would have let it send more. The
 * windows and the Nagle rule themselves are no reason here: an
 * acknowledgment or the persist timer ends those waits. While a record is
 * blocked, the persist timer does not start. A blocked record always has a
 * retransmission deadline, which tries again when nothing else ends the block.
 */
enum NetTcpSendBlock {
    NET_TCP_SEND_BLOCK_NONE = 0,
    // A segment of the record waits for the link address of the next hop
    // (NeighborWait). Once all segments of the record have ended, it sends on.
    NET_TCP_SEND_BLOCK_NEIGHBOR,
    // MaxSegmentsPerConnection data segments of the record are on their way.
    // It sends on when one of them has left.
    NET_TCP_SEND_BLOCK_SEGMENTS,
    // The segment was refused for want of room (OS_EBUSY). The record is
    // counted in NetTcp_t.RecordsBlocked, and the end of any segment of the
    // module marks it to send again.
    NET_TCP_SEND_BLOCK_NO_ROOM
};

/**
 * @brief Tells if a segment of a record waits for the link address of its next
 * hop. The frame of such a segment is finished and sits on the neighbor entry
 * (routing/output/neighbor.h), where a newer frame can push it out.
 */
enum NetTcpNeighborWait {
    NET_TCP_NEIGHBOR_WAIT_NONE = 0,
    // NetOutputSend returned OS_EINPROGRESS for a segment. The record sends no
    // second SYN and no more data, and its acknowledgments use the delayed
    // acknowledgment deadline. This lasts until SegmentsInFlight is zero.
    NET_TCP_NEIGHBOR_WAIT_QUEUED
};

/**
 * @brief Where the FIN of the peer is when it arrived ahead of RCV.NXT.
 */
enum NetTcpPeerFin {
    // No FIN is known beyond RCV.NXT.
    NET_TCP_PEER_FIN_NONE = 0,
    // A segment out of order carried the FIN, and all its text was held, so
    // the FIN sits at PeerFinSequence. The FIN is taken once RCV.NXT reaches
    // it. Linux keeps the FIN on its queued segment in the same way.
    NET_TCP_PEER_FIN_HELD
};

/**
 * @brief One range of text that a record holds in the free room of the
 * receive buffer ahead of RCV.NXT: the sequence numbers from First up to End,
 * without End. First is always after RCV.NXT, and End is never past the
 * right edge of the window that was advertised.
 */
typedef struct NetTcpHeldRange {
    uint32_t First;
    uint32_t End;
} NetTcpHeldRange_t;

/**
 * @brief One TCP connection or listener. The slot table keeps its generation.
 *
 * The sequence variables follow RFC 9293 section 3.3.1. The urgent pointers
 * are left out, since urgent data is ignored. All of them are meaningless
 * before the record leaves CLOSED.
 */
typedef struct NetTcpRecord {
    enum NetTcpSocketState SocketState;
    enum NetTcpState       State;
    enum NetTcpOpenKind    OpenKind;
    // The functions of the socket. Only called while SocketState is OPEN or
    // CLOSING.
    NetTcpHandlers_t       Handlers;
    // The port table entry, or NET_PORT_REF_INVALID while unbound and after
    // the connection ended.
    NetPortRef_t           Port;
    // A copy of the addresses and ports of the entry. It stays when the entry
    // is removed, so NetTcpSocketGetTuple still answers, and it gives the
    // ports to the segments without a lookup.
    NetPortTuple_t         Tuple;
    // OS_EOK, or the status of the CONNECT_FAILED or ABORTED event.
    oserr_t                LastError;

    // A listener: the backlog it was given, the number of its connections
    // that count against it, and its list of WAITING connections, oldest
    // first, linked through IncomingNext. NET_SLOT_NONE ends the list.
    uint32_t               Backlog;
    uint32_t               IncomingCount;
    uint32_t               IncomingFirst;
    uint32_t               IncomingLast;
    // A connection of a listener: the listener it counts against until its
    // handshake ended, or a zero generation after that. The listener may be
    // gone, which the generation tells. IncomingNext links the WAITING list
    // of the listener.
    NetTcpSocketRef_t      Listener;
    uint32_t               IncomingNext;

    // Send sequence variables: SND.UNA, SND.NXT, SND.WND, SND.WL1, SND.WL2
    // and ISS. SendNext is one past the highest sequence number ever sent,
    // and never moves back: the acknowledgment checks compare with it, and a
    // retransmission sends from ResendNext instead. MaxSendWindow is the
    // largest window the peer advertised, for the acknowledgment check of
    // RFC 5961 section 5.2. FinSequence is the sequence number of the FIN
    // once SendEnd is FIN_SENT.
    uint32_t               SendUnacknowledged;
    uint32_t               SendNext;
    uint32_t               SendWindow;
    uint32_t               SendWindowSequence;
    uint32_t               SendWindowAcknowledgment;
    uint32_t               MaxSendWindow;
    uint32_t               InitialSendSequence;
    enum NetTcpSendEnd     SendEnd;
    uint32_t               FinSequence;
    // The sequence numbers from ResendNext up to ResendEnd, without
    // ResendEnd, are sent again before anything new. The range is empty when
    // the two are equal. A retransmission deadline sets it to everything in
    // flight (back to SND.UNA), a fast retransmit and a partial
    // acknowledgment to one segment at SND.UNA, and a window of zero that
    // opens to everything in flight again. An acknowledgment past
    // ResendNext moves it up to SND.UNA, and moves an empty range along.
    uint32_t               ResendNext;
    uint32_t               ResendEnd;
    // When the last data segment was handed to the output engine, for the
    // restart after idle of RFC 5681 section 4.1, or NET_TIME_NONE before the
    // first one. PeerSilentSince is the time of the last acceptable
    // acknowledgment of the peer, or the start of the persist timer when that
    // is later. A peer that is silent for longer than
    // RetransmitMaxNanoseconds while its window is zero ends the connection.
    uint64_t               LastDataSent;
    uint64_t               PeerSilentSince;
    // Receive sequence variables: RCV.NXT, RCV.WND and IRS. ReceiveWindow is
    // what the peer may send into, counted from ReceiveNext: the window last
    // read from the buffer, less every byte of text made readable since. So
    // the right edge, ReceiveNext plus ReceiveWindow, never moves left. A FIN
    // takes no room of the buffer, so it moves the right edge one further.
    // Only NetTcpUpdateReceiveWindow raises ReceiveWindow, by the steps of
    // RFC 9293 section 3.8.6.2.2.
    uint32_t               ReceiveNext;
    uint32_t               ReceiveWindow;
    uint32_t               InitialReceiveSequence;
    // The size of the receive buffer: the free room ReceiveSpace reported
    // when the connection was opened, at most NET_TCP_MAX_WINDOW. Half of it
    // is one bound of the step by which the window grows.
    uint32_t               ReceiveBufferSize;
    // ReceiveNext as the last segment with ACK carried it, set when that
    // segment is sent. More than ReceiveMss bytes past it make the
    // acknowledgment go at once. A passive open wrote its SYN-ACK before any
    // text comes. An active open has written nothing with ACK when text
    // comes in the SYN-ACK of the peer, but then the acknowledgment goes at
    // once anyway, since the handshake ended.
    uint32_t               AcknowledgedNext;
    // The size of a full segment from the peer, as this side sees it: the
    // largest text of a received segment, never above LocalMss. It starts at
    // the smaller of LocalMss and NET_TCP_DEFAULT_MSS when the connection is
    // ESTABLISHED. Linux keeps the same estimate (icsk_ack.rcv_mss,
    // tcp_measure_rcv_mss).
    uint32_t               ReceiveMss;
    // The ranges held ahead of ReceiveNext, in the order of their sequence
    // numbers and never touching each other. Only the first HeldCount are
    // valid.
    NetTcpHeldRange_t      Held[NET_TCP_MAX_HELD_RANGES];
    uint32_t               HeldCount;
    // A FIN of the peer that arrived ahead of ReceiveNext, and its sequence
    // number while PeerFin is HELD.
    enum NetTcpPeerFin     PeerFin;
    uint32_t               PeerFinSequence;

    // The MSS of the peer, from its option or NET_TCP_DEFAULT_MSS, never
    // above LocalMss and never below MinSendMss unless LocalMss is. LocalMss
    // is the MSS this record announced.
    uint16_t               SendMss;
    uint16_t               LocalMss;

    // Congestion control (congestion.c). CongestionWindow and
    // SlowStartThreshold are cwnd and ssthresh of RFC 5681, in bytes.
    // AvoidanceBytes counts acknowledged bytes in congestion avoidance, and
    // the window grows by one SendMss each time it reaches CongestionWindow.
    // DuplicateAcks counts duplicate acknowledgments since the last
    // acknowledgment of new data (RFC 5681 section 2). RecoveryPoint is
    // "recover" of RFC 6582: SND.NXT less one at the start of the last
    // recovery, and ISS less one at the start. Outside recovery it follows
    // SND.UNA, so it never falls 2 GiB behind. PartialAcks counts the partial
    // acknowledgments of the current fast recovery, since only the first one
    // starts the retransmission deadline again (RFC 6582 section 3.2, step
    // 5).
    enum NetTcpRecovery    Recovery;
    uint32_t               CongestionWindow;
    uint32_t               SlowStartThreshold;
    uint32_t               AvoidanceBytes;
    uint32_t               DuplicateAcks;
    uint32_t               RecoveryPoint;
    uint32_t               PartialAcks;

    // The three deadlines, each NET_TIME_NONE while it is not set:
    //   RetransmitDeadline  the oldest SYN, SYN-ACK, text or FIN in flight
    //                       is sent again, or a probe goes, see
    //                       RetransmitUse
    //   AckDeadline         a delayed acknowledgment is sent
    //   LifeDeadline        an incoming connection expires, FIN-WAIT-2
    //                       without a socket or TIME-WAIT ends
    uint64_t               RetransmitDeadline;
    uint64_t               AckDeadline;
    uint64_t               LifeDeadline;
    enum NetTcpRetransmit  RetransmitUse;
    // The one timer queue entry of the record, and the deadline it is set to.
    // The entry is taken with the record and kept until the record is freed.
    // It waits at NET_TCP_TIMER_PARKED while no deadline is set.
    // TimerDeadline is NET_TIME_NONE only while the entry is not in the queue:
    // from the moment it fired until NetTcpOnTimer puts it back, which is the
    // first thing it does, after quiesce, and while the slot is free. The
    // entry is never later than the earliest deadline. It may be earlier,
    // because a deadline that moves later leaves the entry where it is.
    NetTimerRef_t          Timer;
    uint64_t               TimerDeadline;
    // The retransmission time (RTO) and the round trip estimates of RFC 6298
    // section 2 (SRTT and RTTVAR). RoundTrip is zero until the first sample.
    uint64_t               RetransmitTimeout;
    uint64_t               RoundTrip;
    uint64_t               RoundTripVariance;
    // The segment being timed for a sample: its last sequence number and the
    // time it was sent, or NET_TIME_NONE when nothing is timed. One segment is
    // timed at a time. A segment that was sent again, and any segment sent
    // while Retries is set, is never timed (Karn's rule, RFC 6298 section 3).
    uint32_t               TimedSequence;
    uint64_t               TimedSince;
    // How often the retransmission deadline fired in a row without an
    // acknowledgment of new sequence numbers. The retransmission time
    // doubles with each, and the connection fails at the limit. In persist
    // it counts the probes since the window closed, and the time between
    // two probes doubles with each instead, without a limit of the count.
    uint32_t               Retries;
    // How often the SYN or SYN-ACK was sent again before the handshake
    // ended. More than one gives a first congestion window of one segment.
    uint32_t               HandshakeRetries;

    // The segments of the record that NetOutputSend took and that have not
    // ended, and the part of them that are data segments (text or a FIN).
    uint32_t                SegmentsInFlight;
    uint32_t                DataSegmentsInFlight;
    enum NetTcpNeighborWait NeighborWait;
    // Why the last NetTcpOutput stopped short.
    enum NetTcpSendBlock    SendBlock;
    // The status of the last segment of the record that ended or was refused,
    // apart from OS_EBUSY, which says nothing about the peer. A connect that
    // runs out of retries reports OS_EHOSTUNREACHABLE when this is
    // OS_EHOSTUNREACHABLE, which means that the neighbor did not answer.
    oserr_t                 LastSegmentStatus;

    // What the end of the pass does for the record (NET_TCP_PASS bits), and
    // the next record on the pass list of the module, or NET_SLOT_NONE. The
    // record is on the list while PassWork is not zero.
    uint32_t               PassWork;
    uint32_t               PassNext;
} NetTcpRecord_t;

/**
 * @brief Whether a data segment carries its sequence numbers for the first
 * time. Only a FIRST segment may be timed (Karn's rule), and the counters
 * tell new bytes from repeated ones.
 */
enum NetTcpSegmentSend {
    NET_TCP_SEGMENT_SEND_FIRST = 0,
    // Sent again from ResendNext: after a timeout, by a fast retransmit, for
    // a partial acknowledgment or after a window of zero opened.
    NET_TCP_SEGMENT_SEND_AGAIN,
    // A window probe that repeats the byte or the FIN at SND.UNA. ResendNext
    // stays, since a peer without room does not keep it.
    NET_TCP_SEGMENT_SEND_PROBE
};

/**
 * @brief The values of one segment to send. It is a local variable of the
 * function that sends it, and is only read while NetOutputSend runs.
 */
typedef struct NetTcpSegment {
    uint16_t     SourcePort;
    uint16_t     DestinationPort;
    uint32_t     Sequence;
    uint32_t     Acknowledgment;
    uint16_t     Window;
    uint8_t      Flags;
    // The value of the MSS option, or 0 for a segment without options.
    uint16_t     Mss;
    // The bytes of text, at most SendMss, and where they are in the send
    // buffer. SendSpans fills in the spans right before the segment is sent.
    uint32_t     TextLength;
    NetTcpSpan_t Spans[NET_TCP_MAX_SPANS];
    uint32_t     SpanCount;
} NetTcpSegment_t;

/**
 * @brief The values of a received segment, read from its header and options.
 */
typedef struct NetTcpSegmentInfo {
    uint16_t SourcePort;
    uint16_t DestinationPort;
    uint32_t Sequence;
    uint32_t Acknowledgment;
    uint8_t  Flags;
    uint16_t Window;
    // The bytes of header with options, and the bytes of text after it.
    uint32_t HeaderLength;
    uint32_t TextLength;
    // The MSS option of the peer, or 0 if the segment had none. Only a SYN
    // gives it a meaning.
    uint16_t Mss;
} NetTcpSegmentInfo_t;

struct NetTcp {
    NetModuleServices_t    Services;
    NetTcpConfig_t         Config;
    // The number the stack gave the module, for its timer events.
    uint32_t               ModuleNumber;
    enum NetTcpModuleState State;
    NetPortTable_t*        Ports;
    // Slot allocation table and its backing array of records.
    NetSlotTable_t         Slots;
    NetTcpRecord_t*        Records;
    // Segments that NetOutputSend took and that have not ended: those of all
    // records together, of records that are gone, and the resets.
    uint32_t               SegmentsInFlight;
    // Records whose SendBlock is NO_ROOM. While it is nonzero, the end of
    // any segment of the module searches the records and marks these with
    // NET_TCP_PASS_SEND.
    uint32_t               RecordsBlocked;
    // The slot of the last record that sent after it was blocked for want of
    // room. The next search starts behind it, so the blocked records take
    // turns.
    uint32_t               LastUnblocked;
    // The SipHash key of the first sequence numbers.
    uint8_t                SequenceKey[NET_TCP_SEQUENCE_KEY_SIZE];
    // The token bucket of resets and challenge acknowledgments, kept in
    // nanoseconds of credit like the error bucket of ICMP. One reply costs
    // ReplyInterval, and the credit never grows above ReplyCapacity.
    // ReplyCreditTime is the time the credit was last brought up to date.
    uint64_t               ReplyInterval;
    uint64_t               ReplyCapacity;
    uint64_t               ReplyCredit;
    uint64_t               ReplyCreditTime;
    // The first record marked during the pass (PassWork not zero), or
    // NET_SLOT_NONE. The records link through PassNext.
    uint32_t               PassFirst;
    NetTcpStats_t          Stats;
};

/**
 * tcp.c
 */

/**
 * @brief Releases a packet through the packet context of the module.
 */
void
NetTcpReleasePacket(
    _In_    NetTcp_t*       tcp,
    _InOut_ NetPacketRef_t* packet,
    _In_    const char*     what);

/**
 * @brief Resolves a reference of the layer to a record whose SocketState is
 * OPEN.
 *
 * @return The record, or NULL for a stale reference or another SocketState.
 */
NetTcpRecord_t*
NetTcpResolveSocket(
    _In_ NetTcp_t*                tcp,
    _In_ const NetTcpSocketRef_t* ref);

/**
 * @brief Returns the generation of a slot that holds a record.
 */
uint64_t
NetTcpGetGeneration(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot);

/**
 * @brief Tells if a slot still holds the record of a generation.
 */
bool
NetTcpIsCurrent(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  generation);

/**
 * @brief Tells if a record has the functions of a socket: its SocketState is
 * OPEN or CLOSING.
 */
bool
NetTcpHasBuffers(
    _In_ const NetTcpRecord_t* record);

/**
 * @brief The MSS this side sends with: the MSS of the peer (its option, or
 * NET_TCP_DEFAULT_MSS without one) raised to MinSendMss, and never above
 * the MSS this side announced.
 */
uint16_t
NetTcpSendMss(
    _In_ NetTcp_t* tcp,
    _In_ uint16_t  peerMss,
    _In_ uint16_t  localMss);

/**
 * @brief Computes the first sequence number of a connection (RFC 6528): the
 * 4 microsecond clock at now plus SipHash of the tuple with the key of the
 * module.
 *
 * @param tuple The addresses and ports of the connection. Both addresses are
 *              specified and of one family.
 */
uint32_t
NetTcpFirstSequence(
    _In_ NetTcp_t*             tcp,
    _In_ const NetPortTuple_t* tuple,
    _In_ uint64_t              now);

/**
 * @brief Takes a record for a SYN that reached a listener: adds the ACCEPTED
 * entry, fills in the receive side from the segment and appends the record
 * to the WAITING list of the listener. Checks the backlog first.
 *
 * @param listener The slot of the listener.
 * @param received The tuple of the segment: local is its destination.
 * @param segment  The values of the SYN.
 * @param slotOut  Receives the slot of the new record.
 * @return OS_EOK, OS_EOVERFLOW when the backlog of the listener is full, or
 *         OS_EBUSY when no record, timer entry or port entry is free. The
 *         listener is unchanged on failure.
 */
oserr_t
NetTcpTakeIncoming(
    _In_  NetTcp_t*                  tcp,
    _In_  uint32_t                   listener,
    _In_  const NetPortTuple_t*      received,
    _In_  const NetTcpSegmentInfo_t* segment,
    _In_  uint64_t                   now,
    _Out_ uint32_t*                  slotOut);

/**
 * @brief Moves a record to a new state of RFC 9293 and sets what entering it
 * needs. ESTABLISHED leaves the backlog of the listener and starts the data
 * transfer: ReceiveMss, the first congestion window (NetTcpCongestionStart),
 * the retransmission time of RFC 6298 section 5.7 when the SYN or SYN-ACK
 * was sent again, and NET_TCP_PASS_SEND, so bytes that the client wrote
 * during the handshake leave at the end of the pass. TIME-WAIT starts its
 * life deadline, and so does FIN-WAIT-2 of a record without a socket.
 */
void
NetTcpEnterState(
    _In_ NetTcp_t*        tcp,
    _In_ uint32_t         slot,
    _In_ enum NetTcpState state,
    _In_ uint64_t         now);

/**
 * @brief Calls the Event function of a record whose SocketState is OPEN.
 * Other records get no event.
 */
void
NetTcpRaiseEvent(
    _In_ NetTcp_t*            tcp,
    _In_ uint32_t             slot,
    _In_ uint64_t             now,
    _In_ enum NetTcpEventKind kind,
    _In_ oserr_t              status);

/**
 * @brief Ends a connection with an error: a reset from the peer, retries that
 * ran out, a broken buffer, a refused connect. The record goes to CLOSED and
 * loses its port entry and its deadlines. An OPEN socket gets CONNECT_FAILED
 * if its connect had not finished, or ABORTED, and keeps the record until the
 * layer closes it. A CLOSING socket gets RELEASED and the record is freed. Any
 * other record is freed without an event. The caller must not use the record
 * afterwards without checking its generation.
 *
 * @param status The status of the event and of LastError.
 */
void
NetTcpEndConnection(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ oserr_t   status,
    _In_ uint64_t  now);

/**
 * @brief Sends a reset to the synchronized peer of a record, then ends the
 * connection with NetTcpEndConnection. For a broken buffer and for text after
 * a close.
 */
void
NetTcpAbortConnection(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ oserr_t   status,
    _In_ uint64_t  now);

/**
 * @brief Ends a connection that closed in order: the FIN of LAST-ACK was
 * acknowledged, TIME-WAIT is over, or a reset arrived in TIME-WAIT. Like
 * NetTcpEndConnection, except that an OPEN socket gets no event and keeps
 * OS_EOK, and a CLOSING socket gets RELEASED with OS_EOK.
 */
void
NetTcpFinishConnection(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now);

/**
 * @brief Moves a CLOSING record to DETACHED once its FIN was acknowledged and
 * reports RELEASED to the layer. In FIN-WAIT-2 the life deadline of a record
 * without a socket starts.
 */
void
NetTcpReleaseSocket(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now);

/**
 * @brief Frees a record: removes its port entry if it has one, takes it off
 * the WAITING list and the backlog count of its listener, off the pass list
 * and the count of blocked records, cancels its timer entry and returns the
 * slot. References to it become stale. Its segments on their way still leave,
 * and their ends find the record gone. No event is raised.
 */
void
NetTcpFreeRecord(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot);

/**
 * input.c
 */

/**
 * @brief Checks and processes one received IPv4 TCP segment. See
 * NetIpv4Handler_t. Always releases packet, after the steps of the record,
 * since the text step copies the text out of it.
 */
void
NetTcpReceive(
    _In_    void*                  context,
    _In_    uint64_t               now,
    _In_    NetPacketContext_t*    packets,
    _InOut_ NetPacketRef_t*        packet,
    _In_    const NetIpv4Header_t* header);

/**
 * output.c
 */

/**
 * @brief Sends the SYN of SYN-SENT, or the SYN-ACK of a record that has the
 * SYN of its peer, with the MSS option, and starts the retransmission
 * deadline if it is not running. Nothing is sent while a segment of the record
 * waits for the link address (NeighborWait). A segment that the output engine
 * refuses counts as lost, and the retransmission deadline sends it again.
 * Calls no function of the socket.
 */
void
NetTcpSendSyn(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now);

/**
 * @brief Sends what a synchronized record may send now, as DATA segments. It
 * runs only at the end of a pass (NetTcpOnPassEnd), for a record marked with
 * NET_TCP_PASS_SEND, in a state that sends (ESTABLISHED, CLOSE-WAIT, and
 * FIN-WAIT-1, CLOSING and LAST-ACK while their FIN is not acknowledged). In
 * this order:
 *   1. Nothing while a segment of the record waits for the link address.
 *   2. SendLength is read once. A count below the bytes in flight resets the
 *      connection with OS_EPROTOCOL.
 *   3. The range from ResendNext to ResendEnd is sent again, one segment of
 *      at most SendMss at a time, inside the congestion window and the
 *      window of the peer.
 *   4. New bytes from SendNext, while the window of the peer, the
 *      congestion window and the Nagle rule allow. The FIN rides on the
 *      segment that holds the last byte, or follows alone, and needs one
 *      sequence number of window like a byte. A segment with the FIN is
 *      exempt from the Nagle rule.
 * Before new bytes leave, the congestion window restarts after an idle time
 * (RFC 5681 section 4.1). A segment smaller than SendMss also leaves when it
 * fills half the largest window of the peer (RFC 9293 section 3.8.6.2.1).
 * Sending stops at MaxSegmentsPerConnection data segments on their way, at a
 * segment that waits for the link address, and when there is no room. SendBlock
 * says which, and the retransmission deadline runs meanwhile. When bytes or the
 * FIN still wait, nothing is in flight and nothing blocked the send, the
 * windows held them back, and the persist timer starts. A segment that the
 * engine refuses for another reason counts as lost, and the retransmission
 * deadline sends it again. The text of each segment is asked from SendSpans
 * right before it is sent. Any error of a function of the socket
 * resets the connection with NetTcpAbortConnection, so the caller checks the
 * generation afterwards.
 *
 * @return The number of data segments the output engine took. Each carries
 *         the acknowledgment and the window of the record as they are now.
 */
uint32_t
NetTcpOutput(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now);

/**
 * @brief Sends one window probe for the persist timer (RFC 9293 section
 * 3.8.6.1). It runs only at the end of a pass, for a record marked with
 * NET_TCP_PASS_PROBE. With a window of zero the probe is one byte past the
 * window: the byte at SND.UNA, new or sent again, or the FIN when no byte
 * is left. With a window too small for silly window avoidance it sends what
 * the window takes, at most one SendMss, as the override of RFC 9293 section
 * 3.8.6.2.1, and the deadline is for segments in flight again. What a window
 * of zero refused is sent again when an acknowledgment opens the window.
 * Reads SendLength like NetTcpOutput and may end the connection the same
 * ways. Counted in WindowProbes.
 *
 * @return The number of data segments the output engine took, 0 or 1.
 */
uint32_t
NetTcpSendProbe(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now);

/**
 * @brief Sends a reset that ends a synchronized record: <SEQ=SND.NXT>
 * <CTL=RST>. Used for NET_TCP_CLOSE_RESET, for a broken buffer and for text
 * after a close. Not rate limited. The segment is counted for no record, since
 * the record is freed or ends right after the call.
 */
void
NetTcpSendRecordReset(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now);

/**
 * @brief Answers a received segment with a reset (RFC 9293 section 3.10.7.1):
 * <SEQ=SEG.ACK><CTL=RST> for a segment with ACK, and otherwise
 * <SEQ=0><ACK=SEG.SEQ+SEG.LEN><CTL=RST,ACK>. Never answers a reset. Takes a
 * token of the rate limit. The reset leaves through the interface the segment
 * came in on, from the address it was sent to.
 */
void
NetTcpReplyReset(
    _In_ NetTcp_t*                  tcp,
    _In_ uint64_t                   now,
    _In_ const NetIpv4Header_t*     header,
    _In_ const NetTcpSegmentInfo_t* segment);

/**
 * @brief Takes one token of the rate limit of resets and challenge
 * acknowledgments.
 *
 * @return true if a reply may be sent, false if the limit was reached, which
 *         is counted in RepliesLimited.
 */
bool
NetTcpTakeReplyToken(
    _In_ NetTcp_t* tcp,
    _In_ uint64_t  now);

/**
 * @brief Adds work for the end of the pass to a record (NET_TCP_PASS bits).
 * The record joins the pass list if it is not on it. Calls no function of
 * the socket, so the calls of the layer and the completion of a segment may
 * use it.
 *
 * @param work One or more NET_TCP_PASS bits.
 */
void
NetTcpMarkPass(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint32_t  work);

/**
 * @brief Marks a challenge acknowledgment (RFC 5961) if the rate limit allows
 * one. It goes out at the end of the pass with the newest values, and joins
 * any other acknowledgment of the record in that pass.
 */
void
NetTcpMarkChallengeAck(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now);

/**
 * @brief Does the work of every record on the pass list once and empties
 * the list. For each record, in this order:
 *   1. The window is read (NetTcpUpdateReceiveWindow) when the record
 *      acknowledges now, sends or probes, or has a WINDOW mark without a
 *      delayed acknowledgment.
 *   2. NET_TCP_PASS_PROBE runs NetTcpSendProbe, else NET_TCP_PASS_SEND
 *      runs NetTcpOutput.
 *   3. A data segment of step 2 carries the acknowledgment, which clears
 *      AckDeadline. Otherwise ACK_NOW sends a plain acknowledgment, else
 *      ACK_DELAYED sets AckDeadline if it is not set, else WINDOW sends one
 *      when the right edge of the window moved.
 * A plain acknowledgment sets AckDeadline instead when there is no room or a
 * segment of the record waits for the link address. Records that are marked
 * while the list is worked through, by a completion that runs inside the send
 * of another segment, are worked through in the same call. See
 * NetModule_t.OnPassEnd.
 */
void
NetTcpOnPassEnd(
    _In_ void*    context,
    _In_ uint64_t now);

/**
 * @brief Asks ReceiveSpace of a record that was just given its socket
 * functions for the window of its SYN or SYN-ACK. Keeps the free room, at
 * most NET_TCP_MAX_WINDOW, as ReceiveWindow and as ReceiveBufferSize.
 *
 * @return OS_EOK, or the error of ReceiveSpace.
 */
oserr_t
NetTcpStartReceiveWindow(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record);

/**
 * @brief Asks ReceiveSpace of an OPEN or CLOSING record for its free room and
 * raises ReceiveWindow by the rule of RFC 9293 section 3.8.6.2.2: the right
 * edge moves only when it can move by at least the smaller of LocalMss and
 * half of ReceiveBufferSize, and the window is at most NET_TCP_MAX_WINDOW and
 * at most the free room. The right edge never moves left, also when the
 * buffer reports less room than before. A record without socket functions
 * keeps the ReceiveWindow it has.
 *
 * @param movedOut Receives true when the right edge moved.
 * @return OS_EOK, or the error of ReceiveSpace.
 */
oserr_t
NetTcpUpdateReceiveWindow(
    _In_  NetTcp_t*       tcp,
    _In_  NetTcpRecord_t* record,
    _Out_ bool*           movedOut);

/**
 * timer.c
 */

/**
 * @brief Puts the timer queue entry of a new record into the queue, at
 * NET_TCP_TIMER_PARKED.
 *
 * @return OS_EOK, or the error of NetTimerSchedule, which is logged.
 */
oserr_t
NetTcpAddTimer(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot);

/**
 * @brief Handles the timer event of a record. See NetModule_t.OnTimer. A
 * stale event is ignored. Every deadline that is due is handled, and the
 * entry is set to the earliest one left. A SYN or SYN-ACK is sent again at
 * once, since that needs no function of the socket. For text or a FIN the
 * deadline only prepares the retransmission (the retry count, the doubled
 * time, the congestion window and the range from ResendNext) and marks
 * NET_TCP_PASS_SEND, so the end of the pass sends it. With nothing in flight
 * it marks NET_TCP_PASS_SEND for a send that was held back, and counts
 * nothing. In persist, or against a window of zero, it marks
 * NET_TCP_PASS_PROBE, counts the probe without a limit, and ends the
 * connection only when the peer acknowledged nothing for
 * RetransmitMaxNanoseconds (as Linux tcp_retransmit_timer does).
 */
void
NetTcpOnTimer(
    _In_ void*                  context,
    _In_ uint64_t               now,
    _In_ const NetTimerEvent_t* event);

/**
 * @brief Brings the timer queue entry of a record in line with its deadlines
 * after one of them changed. An earlier deadline moves the entry at once. A
 * later one leaves it, and the entry finds nothing due when it fires.
 */
void
NetTcpUpdateTimer(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot);

/**
 * @brief Sets the retransmission deadline for segments in flight to now plus
 * the retransmission time if it is not set. A persist deadline that runs is
 * left as it is.
 */
void
NetTcpStartRetransmit(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now);

/**
 * @brief Clears the retransmission deadline and the retry count, after what
 * it guarded was acknowledged.
 */
void
NetTcpStopRetransmit(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot);

/**
 * @brief Starts the persist timer of a record if its retransmission deadline
 * is not set: now plus the retransmission time doubled once for each probe
 * sent since the window closed (Retries), at most RetransmitMaxNanoseconds.
 * The first start also sets PeerSilentSince to now. Call it only while
 * SendWindow is zero, or while nothing is in flight.
 */
void
NetTcpStartPersist(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now);

/**
 * @brief Ends the persist timer of a record, when the peer opened its window
 * or when a segment left into an open window: the retry count goes back to
 * zero, and the deadline is for segments in flight again, if any are. Does
 * nothing while the deadline is not a persist deadline.
 */
void
NetTcpEndPersist(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now);

/**
 * @brief Sets the life deadline of a record to now plus lifetime, replacing
 * the one it had.
 */
void
NetTcpSetLifeDeadline(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  lifetime,
    _In_ uint64_t  now);

/**
 * @brief Takes a round trip sample into the estimates of a record and
 * computes its retransmission time again (RFC 6298 section 2), kept between
 * RetransmitMinNanoseconds and RetransmitMaxNanoseconds.
 */
void
NetTcpAddRoundTrip(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record,
    _In_ uint64_t        sample);

/**
 * @brief Clears the three deadlines of a record. The entry stays and is
 * moved by NetTcpUpdateTimer if needed.
 */
void
NetTcpClearDeadlines(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot);

/**
 * @brief Removes the timer queue entry of a record that is freed, if it is in
 * the queue.
 */
void
NetTcpRemoveTimer(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot);

/**
 * congestion.c
 */

/**
 * @brief Sets the congestion window of a record that reached ESTABLISHED:
 * the first window of RFC 6928, InitialWindowSegments segments of SendMss
 * and at most max(2 * SendMss, NET_TCP_INITIAL_WINDOW_LIMIT) bytes, or one
 * SendMss when the SYN or SYN-ACK was sent again more than once (as Linux
 * tcp_init_transfer). The slow start threshold starts at
 * NET_TCP_INITIAL_SLOW_START_THRESHOLD, and RecoveryPoint one below ISS, so
 * the first data segment may have a fast retransmit.
 */
void
NetTcpCongestionStart(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record);

/**
 * @brief An acknowledgment moved SND.UNA by acknowledged sequence numbers of
 * text or a FIN. Call it after SND.UNA moved.
 *   - Outside recovery (RFC 5681 section 3.1): in slow start the window
 *     grows by the acknowledged bytes, at most one SendMss, in congestion
 *     avoidance by one SendMss for each window of acknowledged bytes.
 *   - In fast recovery (RFC 6582 section 3.2): an acknowledgment past
 *     RecoveryPoint ends it with a window of min(ssthresh, max(FlightSize,
 *     SendMss) + SendMss) (option 1 of step 3). A partial one sends the
 *     next segment again at once and deflates the window by the
 *     acknowledged bytes, adding one SendMss back when that was at least
 *     one SendMss (step 5).
 *   - After a timeout: slow start, and the recovery ends once RecoveryPoint
 *     is acknowledged.
 * The window never passes NET_TCP_MAX_CONGESTION_WINDOW. DuplicateAcks goes
 * back to zero.
 *
 * @param acknowledged Sequence numbers newly acknowledged, nonzero.
 * @return false for a partial acknowledgment of fast recovery other than the
 *         first, which must not start the retransmission deadline again
 *         (RFC 6582 section 3.2, step 5), true otherwise.
 */
bool
NetTcpCongestionAcknowledged(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record,
    _In_ uint32_t        acknowledged);

/**
 * @brief A duplicate acknowledgment by the test of RFC 5681 section 2, which
 * the caller applies. In fast recovery each one adds one SendMss to the
 * window. Outside recovery the third one starts a fast retransmit when the
 * acknowledgment covers more than RecoveryPoint (RFC 6582 section 3.2,
 * step 2): ssthresh = max(FlightSize / 2, 2 * SendMss), the segment at
 * SND.UNA is sent again, cwnd = ssthresh + 3 * SendMss. After a timeout the
 * acknowledgment never covers more than RecoveryPoint, so it changes
 * nothing.
 */
void
NetTcpCongestionDuplicate(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record);

/**
 * @brief The retransmission deadline fired for text or a FIN (RFC 5681
 * section 3.1, RFC 6582 section 3.2, step 4): the slow start threshold
 * becomes max(FlightSize / 2, 2 * SendMss), the window becomes one SendMss,
 * RecoveryPoint becomes SND.NXT less one, the recovery is TIMEOUT, and
 * everything in flight is to be sent again from SND.UNA (ResendNext and
 * ResendEnd).
 */
void
NetTcpCongestionTimedOut(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record);

/**
 * @brief The restart after idle of RFC 5681 section 4.1: when nothing is in
 * flight and no data segment left for longer than the retransmission time,
 * the window is lowered to the first window if it is larger.
 */
void
NetTcpCongestionRestartIdle(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record,
    _In_ uint64_t        now);

/**
 * assembly.c
 */

/**
 * @brief What NetTcpHeldInsert did with a range of text ahead of RCV.NXT.
 */
enum NetTcpHeldResult {
    // The range was added, alone or joined with held ranges. The caller
    // copies its text into the receive buffer.
    NET_TCP_HELD_ADDED = 0,
    // Held ranges cover the whole range already. Nothing needs to be copied.
    NET_TCP_HELD_COVERED,
    // The list was full and the range lay past every held range. It was not
    // kept and its text is not copied.
    NET_TCP_HELD_FULL,
    // The list was full, so the held range furthest from RCV.NXT was
    // forgotten, with a held FIN at its end, and the new range, which lies
    // before it, was added. Linux also drops the end of its queue first
    // (tcp_prune_ofo_queue). The caller copies the text.
    NET_TCP_HELD_REPLACED
};

/**
 * @brief Adds the range from first up to end, without end, to the held list
 * of a record, joined with any range it touches or overlaps.
 *
 * @param first The first sequence number. Must be after ReceiveNext.
 * @param end   One past the last sequence number. Must be after first and not
 *              past the right edge of the window.
 */
enum NetTcpHeldResult
NetTcpHeldInsert(
    _In_ NetTcpRecord_t* record,
    _In_ uint32_t        first,
    _In_ uint32_t        end);

/**
 * @brief Takes every held range that starts at or before next off the list,
 * after the text up to next was copied in order.
 *
 * @param next The new end of the text in order.
 * @return The end of the text in order including the ranges that joined:
 *         next, or the End of the last range taken if that is later.
 */
uint32_t
NetTcpHeldJoin(
    _In_ NetTcpRecord_t* record,
    _In_ uint32_t        next);

/**
 * options.c
 */

/**
 * @brief Reads the options of a received header. Only the MSS option is
 * read, and only the steps for a SYN use it. Unknown options are skipped by
 * their length. An option with a length below 2 or past the end of the
 * header ends the list, and the options before it stay valid (as Linux does
 * in tcp_parse_options). An MSS option of another length than 4 is skipped.
 *
 * @param options The bytes after the 20 bytes of the plain header.
 * @param length  Number of option bytes, at most 40.
 * @param segment Receives Mss, or 0 without the option.
 * @return true if the whole list was read, false if a bad length ended it,
 *         which the caller counts in BadOptions.
 */
bool
NetTcpReadOptions(
    _In_    const uint8_t*       options,
    _In_    uint32_t             length,
    _InOut_ NetTcpSegmentInfo_t* segment);

/**
 * @brief Writes the MSS option.
 *
 * @param mss    The value to announce.
 * @param buffer Receives NET_TCP_OPTION_MSS_SIZE bytes.
 */
void
NetTcpWriteMssOption(
    _In_  uint16_t mss,
    _Out_ uint8_t* buffer);

#endif //!__NETD_TCP_TCP_PRIVATE_H__
