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
 * Building and sending TCP segments: SYN, SYN-ACK, FIN, acknowledgments and
 * resets, the acknowledgments of the end of a pass, the receive window with
 * its window updates, and the rate limit of resets and challenge
 * acknowledgments.
 *
 * Every segment is one packet for NetOutputSend. Its values are a local
 * variable, which __WriteSegment writes into the frame inside that call. The
 * text of a data segment is copied from the spans of the send buffer in the
 * same call. The module keeps nothing about a segment that was sent except
 * counts, and __OnSegmentCompleted hears of its end once. The status of the
 * call decides what follows:
 *   OS_EOK            The bridge has the frame.
 *   OS_EINPROGRESS    The frame waits for the link address of the next hop, with
 *                     the values it was built with. The connection sends no
 *                     second SYN and no more data until all its segments ended
 *                     (NeighborWait).
 *   OS_EBUSY          There was no room. Data waits until a segment of the
 *                     module ends, and an acknowledgment for the delayed
 *                     acknowledgment time. Neither counts as lost.
 *   Any other status  The segment counts as lost.
 *
 * NetTcpOutput decides what a connection sends: what the retransmission
 * deadline, a fast retransmit, a partial acknowledgment or a window that
 * opened again left to send again first, then new bytes and the FIN, inside
 * the window of the peer and the congestion window, by the Nagle rule and
 * silly window avoidance, and at most MaxSegmentsPerConnection data segments
 * on their way at once. When the window of the peer holds everything back,
 * it starts the persist timer, and NetTcpSendProbe sends the window probe
 * when that fires. Both run only at the end of a pass (NetTcpOnPassEnd),
 * which is free of the layer.
 */

#include "tcp-private.h"
#include "../../base/packet/checksum.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <string.h>

// The completion cookie of a segment: the slot of its record in the low 31
// bits, a bit that is set for a data segment, and the low 32 bits of the
// generation of the record in the high half. A slot would have to be used 2^32
// times while one segment is on its way before an old cookie could match a new
// record. A segment that belongs to no record names a slot that no table has.
#define __COOKIE_DATA      0x80000000U
#define __COOKIE_NO_RECORD 0x7FFFFFFFU

/**
 * Building a segment.
 */

// Starts the values of a segment of a record: the ports of its connection, and
// the acknowledgment and the window it has now. The caller sets the sequence
// number and what a SYN or a data segment has besides.
static void
__InitRecordSegment(
    _In_  const NetTcpRecord_t* record,
    _Out_ NetTcpSegment_t*      segment)
{
    memset(segment, 0, sizeof(*segment));
    segment->SourcePort = record->Tuple.LocalPort;
    segment->DestinationPort = record->Tuple.RemotePort;
    segment->Acknowledgment = record->ReceiveNext;
    segment->Window = (uint16_t)record->ReceiveWindow;
    segment->Flags = NET_TCP_FLAG_ACK;
}

// Fills in the target of a segment of a record. The local address of the
// connection is kept, so a retry cannot leave from another one.
static void
__InitRecordTarget(
    _In_  const NetTcpRecord_t* record,
    _Out_ NetOutputTarget_t*    target)
{
    memset(target, 0, sizeof(*target));
    target->Destination = record->Tuple.RemoteAddress;
    target->HasSource = true;
    target->Source = record->Tuple.LocalAddress;
    target->Broadcast = NET_OUTPUT_BROADCAST_DENIED;
}

// Tells if a segment is a data segment: it has text or a FIN.
static bool
__IsDataSegment(
    _In_ const NetTcpSegment_t* segment)
{
    return segment->TextLength != 0 || (segment->Flags & NET_TCP_FLAG_FIN) != 0;
}

// The length of the header of a segment with its option.
static uint32_t
__HeaderLength(
    _In_ const NetTcpSegment_t* segment)
{
    return segment->Mss != 0 ? NET_TCP_SYN_HEADER_SIZE : NET_TCP_HEADER_SIZE;
}

// The sequence number of a plain acknowledgment: SND.NXT, or the right edge
// of the window of the peer when SND.NXT lies past it, so the peer finds the
// segment acceptable. Linux does the same (tcp_acceptable_seq).
static uint32_t
__AcknowledgmentSequence(
    _In_ const NetTcpRecord_t* record)
{
    uint32_t edge = NetTcpSequenceAdd(record->SendUnacknowledged, record->SendWindow);

    return NetTcpSequenceIsBefore(edge, record->SendNext) ? edge : record->SendNext;
}

// Appends the text of a data segment to its frame, from the spans of the send
// buffer. A segment without text appends nothing.
static oserr_t
__WriteText(
    _In_    const NetTcpSegment_t* segment,
    _InOut_ NetFrame_t*            frame)
{
    uint32_t i;
    oserr_t  oserr;

    for (i = 0; i < segment->SpanCount; i++) {
        if (segment->Spans[i].Length == 0) {
            continue;
        }
        oserr = NetFrameAppend(frame, segment->Spans[i].Data, segment->Spans[i].Length);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}

// Writes a TCP segment into its frame: the header, then the text. It only runs
// inside NetOutputSend, so the values and the spans of the segment are still
// valid. The checksum field holds the folded pseudo-header sum, and the adapter
// (or netd in software) finishes it. A zero result is stored as it is, which
// TCP allows. See NetOutputWriteSegment_t.
static oserr_t
__WriteSegment(
    _In_    void*                        context,
    _In_    uint64_t                     now,
    _In_    NetPacketContext_t*          packets,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame)
{
    const NetTcpSegment_t* segment = context;
    NetChecksum_t          pseudo;
    uint8_t                header[NET_TCP_SYN_HEADER_SIZE];
    uint32_t               headerLength = __HeaderLength(segment);
    uint32_t               start = NetFrameGetLength(frame);
    oserr_t                oserr;

    memset(header, 0, sizeof(header));
    DDKWriteBe16(&header[NET_TCP_OFFSET_SOURCE_PORT], segment->SourcePort);
    DDKWriteBe16(&header[NET_TCP_OFFSET_DESTINATION_PORT], segment->DestinationPort);
    DDKWriteBe32(&header[NET_TCP_OFFSET_SEQUENCE], segment->Sequence);
    DDKWriteBe32(&header[NET_TCP_OFFSET_ACKNOWLEDGMENT], segment->Acknowledgment);
    // The data offset counts 32-bit words in the high four bits.
    header[NET_TCP_OFFSET_DATA_OFFSET] = (uint8_t)((headerLength / 4) << 4);
    header[NET_TCP_OFFSET_FLAGS] = segment->Flags;
    DDKWriteBe16(&header[NET_TCP_OFFSET_WINDOW], segment->Window);
    if (segment->Mss != 0) {
        NetTcpWriteMssOption(segment->Mss, &header[NET_TCP_HEADER_SIZE]);
    }

    NetChecksumInit(&pseudo);
    oserr = NetChecksumAddPseudoIpv4(&pseudo, input->Choice->Source.Bytes, input->Destination->Bytes,
                                     NET_IP_PROTOCOL_TCP, input->SegmentLength);
    if (oserr != OS_EOK) {
        ERROR("NET-TCP: summing the pseudo-header of a segment failed: %u", oserr);
        return oserr;
    }
    // NetChecksumFinish returns the inverted sum, while the adapter expects
    // the pseudo-header sum that is not inverted.
    DDKWriteBe16(&header[NET_TCP_OFFSET_CHECKSUM], (uint16_t)~NetChecksumFinish(&pseudo));

    oserr = NetFrameAppend(frame, header, headerLength);
    if (oserr != OS_EOK) {
        ERROR("NET-TCP: writing the header of a segment failed: %u", oserr);
        return oserr;
    }
    oserr = NetFrameSetChecksum(frame, start, NET_TCP_OFFSET_CHECKSUM, false);
    if (oserr != OS_EOK) {
        ERROR("NET-TCP: asking for the checksum of a segment failed: %u", oserr);
        return oserr;
    }
    oserr = __WriteText(segment, frame);
    if (oserr != OS_EOK) {
        ERROR("NET-TCP: writing the %u bytes of text of a segment failed: %u", segment->TextLength, oserr);
        return oserr;
    }
    return OS_EOK;
}

/**
 * The end of a segment.
 */

// Marks every record that waits for room to send again, now that a segment
// ended. The record behind the one that was served last gets the first turn, so
// that a record with a low slot is not passed over each time. The end of the
// pass starts with the record that was marked last, so the search runs
// backwards and comes to that record at its end. It only runs while such
// records exist, which is rare, so the table is searched instead of keeping a
// list.
static void
__WakeBlocked(
    _In_ NetTcp_t* tcp)
{
    uint32_t slot = tcp->LastUnblocked;
    uint32_t i;

    for (i = 0; i < tcp->Config.MaxSockets; i++) {
        if (NetSlotTableIsUsed(&tcp->Slots, slot) && tcp->Records[slot].SendBlock == NET_TCP_SEND_BLOCK_NO_ROOM) {
            NetTcpMarkPass(tcp, slot, NET_TCP_PASS_SEND);
        }
        slot = slot == 0 ? tcp->Config.MaxSockets - 1 : slot - 1;
    }
}

// Counts the end of a segment for its record. Only a segment that left marks
// the record to send on. A segment that was dropped is left to the
// retransmission deadline. Otherwise connections behind one gateway that does
// not answer would push each other out of its queue without end within one pass.
static void
__EndRecordSegment(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  cookie,
    _In_ oserr_t   status)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    bool            sendOn = false;

    record->SegmentsInFlight--;
    if ((cookie & __COOKIE_DATA) != 0) {
        record->DataSegmentsInFlight--;
        sendOn = true;
    }
    // Data can be held back behind a waiting segment of any kind.
    if (record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED && record->SegmentsInFlight == 0) {
        record->NeighborWait = NET_TCP_NEIGHBOR_WAIT_NONE;
        sendOn = true;
    }
    // OS_EBUSY says that this host had no room, and nothing about the peer.
    if (status != OS_EBUSY) {
        record->LastSegmentStatus = status;
    }
    if (status == OS_EOK && sendOn) {
        NetTcpMarkPass(tcp, slot, NET_TCP_PASS_SEND);
    }
}

// Handles the end of a segment that NetOutputSend took. It runs once for each
// of them, and it can run inside the send of another segment, so it sends
// nothing, raises no event and calls no function of a socket. It only counts,
// and marks records for the end of the pass. The record may be gone or replaced
// by now, and is left alone then. The place of the segment is free all the same,
// so the records that wait for room are marked in every case. See
// NetOutputPacketCompletion_t.
static void
__OnSegmentCompleted(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    NetTcp_t* tcp = context;
    uint32_t  slot = (uint32_t)cookie & ~__COOKIE_DATA;
    uint32_t  generation = (uint32_t)(cookie >> 32);

    tcp->SegmentsInFlight--;
    if (status == OS_EOK) {
        tcp->Stats.SegmentsCompleted++;
    } else {
        tcp->Stats.SegmentsFailed++;
    }

    if (NetSlotTableIsUsed(&tcp->Slots, slot) && (uint32_t)tcp->Slots.Status[slot].Generation == generation) {
        __EndRecordSegment(tcp, slot, cookie, status);
    }
    // These are marked last and so come first at the end of the pass, before
    // the record whose segment just ended can take the free place.
    if (tcp->RecordsBlocked != 0) {
        __WakeBlocked(tcp);
    }
}

/**
 * Handing a segment to the output engine.
 */

// Sends one segment and returns the status of NetOutputSend. A segment that is
// refused is counted in SegmentsRefused.
static oserr_t
__SubmitSegment(
    _In_ NetTcp_t*                tcp,
    _In_ NetTcpSegment_t*         segment,
    _In_ const NetOutputTarget_t* target,
    _In_ uint64_t                 cookie,
    _In_ uint64_t                 now)
{
    NetOutputPacket_t packet;
    oserr_t           oserr;

    memset(&packet, 0, sizeof(packet));
    packet.Target = *target;
    packet.Protocol = NET_IP_PROTOCOL_TCP;
    packet.Ip.HopLimit = tcp->Config.HopLimit;
    packet.WriteSegment = __WriteSegment;
    packet.WriteSegmentContext = segment;
    packet.SegmentLength = __HeaderLength(segment) + segment->TextLength;
    packet.Sender = NET_FRAME_SENDER_TCP;
    packet.Completion.Function = __OnSegmentCompleted;
    packet.Completion.Context = tcp;
    packet.Completion.Cookie = cookie;

    oserr = NetOutputSend(tcp->Services.Output, &packet, now);
    if (oserr != OS_EOK && oserr != OS_EINPROGRESS) {
        // Nothing was kept, and no completion follows.
        TRACE("NET-TCP: a segment of %u bytes from port %u to port %u was refused: %u",
              packet.SegmentLength, segment->SourcePort, segment->DestinationPort, oserr);
        tcp->Stats.SegmentsRefused++;
        return oserr;
    }

    // The completion of this segment comes later. The send may have run the
    // completion of an older one, whose place it took. That one was counted by
    // its own send, so the count never passes zero.
    tcp->SegmentsInFlight++;
    tcp->Stats.SegmentsAccepted++;
    return oserr;
}

// Sends a segment of a record to its peer and counts it for the record. See
// __SubmitSegment for the status.
static oserr_t
__SubmitRecordSegment(
    _In_ NetTcp_t*        tcp,
    _In_ uint32_t         slot,
    _In_ NetTcpSegment_t* segment,
    _In_ uint64_t         now)
{
    NetTcpRecord_t*   record = &tcp->Records[slot];
    uint64_t          cookie = (NetTcpGetGeneration(tcp, slot) << 32) | slot;
    NetOutputTarget_t target;
    oserr_t           oserr;

    if (__IsDataSegment(segment)) {
        cookie |= __COOKIE_DATA;
    }
    __InitRecordTarget(record, &target);
    oserr = __SubmitSegment(tcp, segment, &target, cookie, now);
    if (oserr == OS_EBUSY) {
        return oserr;
    }
    if (oserr != OS_EOK && oserr != OS_EINPROGRESS) {
        // The status counts as the last one of the record, for example
        // OS_EHOSTUNREACHABLE while the neighbor is known not to answer.
        record->LastSegmentStatus = oserr;
        return oserr;
    }

    record->SegmentsInFlight++;
    if (__IsDataSegment(segment)) {
        record->DataSegmentsInFlight++;
    }
    if (oserr == OS_EINPROGRESS) {
        record->NeighborWait = NET_TCP_NEIGHBOR_WAIT_QUEUED;
    }
    // The rule of the immediate acknowledgment counts from the last number that
    // was sent to the peer.
    if ((segment->Flags & NET_TCP_FLAG_ACK) != 0) {
        record->AcknowledgedNext = segment->Acknowledgment;
    }
    return oserr;
}

// Starts a round trip sample with a segment that was just sent. last is its
// last sequence number, and the sample is taken when that is acknowledged. One
// segment at a time is timed: a SYN, or a data segment that carries its
// sequence numbers for the first time. Nothing is timed while the
// retransmission deadline has fired without an acknowledgment since (Karn's
// rule, RFC 6298 section 3). If the segment waits for the link address, the
// sample includes that wait.
static void
__TimeSegment(
    _In_ NetTcpRecord_t* record,
    _In_ uint32_t        last,
    _In_ uint64_t        now)
{
    if (record->Retries != 0 || record->TimedSince != NET_TIME_NONE) {
        return;
    }
    record->TimedSequence = last;
    record->TimedSince = now;
}

/**
 * SYN and resets of a record.
 */

void
NetTcpSendSyn(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    NetTcpSegment_t values;
    oserr_t         oserr;

    // A SYN that waits for the link address leaves once the address is known,
    // so a second one would only take another place in that queue.
    if (record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_NONE) {
        __InitRecordSegment(record, &values);
        values.Sequence = record->InitialSendSequence;
        values.Mss = record->LocalMss;
        values.Flags |= NET_TCP_FLAG_SYN;
        if (record->State == NET_TCP_STATE_SYN_SENT) {
            // Nothing came from the peer yet that could be acknowledged.
            values.Flags = NET_TCP_FLAG_SYN;
            values.Acknowledgment = 0;
        }
        oserr = __SubmitRecordSegment(tcp, slot, &values, now);
        if (oserr == OS_EOK || oserr == OS_EINPROGRESS) {
            __TimeSegment(record, values.Sequence, now);
        }
    }
    NetTcpStartRetransmit(tcp, slot, now);
}

void
NetTcpSendRecordReset(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t*   record = &tcp->Records[slot];
    NetOutputTarget_t target;
    NetTcpSegment_t   values;
    oserr_t           oserr;

    // RFC 9293 section 3.10.5 (ABORT): <SEQ=SND.NXT><CTL=RST>. The segment is
    // counted for no record, because the record ends right after this.
    memset(&values, 0, sizeof(values));
    values.SourcePort = record->Tuple.LocalPort;
    values.DestinationPort = record->Tuple.RemotePort;
    values.Sequence = record->SendNext;
    values.Flags = NET_TCP_FLAG_RST;
    __InitRecordTarget(record, &target);
    oserr = __SubmitSegment(tcp, &values, &target, __COOKIE_NO_RECORD, now);
    if (oserr != OS_EOK && oserr != OS_EINPROGRESS) {
        // The peer learns of the end from its next segment, which gets a
        // reset as one for no connection.
        return;
    }
    tcp->Stats.ResetsSent++;
}

/**
 * Data segments.
 */

/**
 * @brief The next data segment that NetTcpOutput may send: its first
 * sequence number, its bytes of text and its flags, and whether its sequence
 * numbers leave for the first time.
 */
typedef struct __NextSegment {
    uint32_t               Sequence;
    uint32_t               TextLength;
    uint8_t                Flags;
    enum NetTcpSegmentSend Send;
} __NextSegment_t;

// Tells if a state sends text or a FIN: the states before the FIN of this
// side was acknowledged.
static bool
__SendsData(
    _In_ enum NetTcpState state)
{
    return state == NET_TCP_STATE_ESTABLISHED || state == NET_TCP_STATE_CLOSE_WAIT ||
           state == NET_TCP_STATE_FIN_WAIT_1 || state == NET_TCP_STATE_CLOSING || state == NET_TCP_STATE_LAST_ACK;
}

// Counts the sequence numbers in flight that hold text: SND.UNA to SND.NXT,
// less the FIN when it was sent and not acknowledged. The SYN is never in
// flight in a state that sends data.
static uint32_t
__TextInFlight(
    _In_ const NetTcpRecord_t* record)
{
    uint32_t flight = NetTcpSequenceDistance(record->SendUnacknowledged, record->SendNext);

    if (record->SendEnd == NET_TCP_SEND_END_FIN_SENT &&
        NetTcpSequenceIsInside(record->FinSequence, record->SendUnacknowledged, flight)) {
        flight--;
    }
    return flight;
}

// The room the windows leave after pipe sequence numbers counted from
// SND.UNA: the smaller of the window of the peer and the congestion window,
// less the pipe.
static uint32_t
__UsableWindow(
    _In_ const NetTcpRecord_t* record,
    _In_ uint32_t              pipe)
{
    uint32_t window = record->SendWindow < record->CongestionWindow ? record->SendWindow : record->CongestionWindow;

    return window > pipe ? window - pipe : 0;
}

// Picks the next segment of the range that the retransmission deadline left
// to send again, from ResendNext up to ResendEnd. After a timeout only what
// was sent again counts as in flight, so the pipe is the distance from
// SND.UNA to ResendNext. Returns false when the windows leave no room.
static bool
__NextResend(
    _In_  const NetTcpRecord_t* record,
    _In_  uint32_t              textEnd,
    _Out_ __NextSegment_t*      nextOut)
{
    uint32_t usable = __UsableWindow(record, NetTcpSequenceDistance(record->SendUnacknowledged, record->ResendNext));
    uint32_t range = NetTcpSequenceDistance(record->ResendNext, record->ResendEnd);
    bool     hasFin = record->SendEnd == NET_TCP_SEND_END_FIN_SENT &&
                      NetTcpSequenceIsInside(record->FinSequence, record->ResendNext, range);
    uint32_t text = hasFin ? range - 1 : range;
    uint32_t length = text;

    if (length > record->SendMss) {
        length = record->SendMss;
    }
    if (length > usable) {
        length = usable;
    }
    // The FIN needs one sequence number of window like a byte.
    hasFin = hasFin && length == text && usable > length;
    if (length == 0 && !hasFin) {
        return false;
    }
    nextOut->Sequence = record->ResendNext;
    nextOut->TextLength = length;
    nextOut->Flags = NET_TCP_FLAG_ACK | (hasFin ? NET_TCP_FLAG_FIN : 0);
    if (length != 0 && NetTcpSequenceAdd(record->ResendNext, length) == textEnd) {
        nextOut->Flags |= NET_TCP_FLAG_PSH;
    }
    nextOut->Send = NET_TCP_SEGMENT_SEND_AGAIN;
    return true;
}

// Picks the next segment of new bytes from SND.NXT, with the FIN when it is
// due and the segment holds the last byte. A segment smaller than SendMss
// waits while earlier sequence numbers are not acknowledged (the Nagle rule
// of RFC 9293 section 3.7.4), and while the windows hold back bytes that
// would fill it and it fills less than half the largest window of the peer
// (silly window avoidance, RFC 9293 section 3.8.6.2.1). A segment with the
// FIN is exempt from both. Returns false when nothing may leave now.
static bool
__NextNew(
    _In_  const NetTcpRecord_t* record,
    _In_  uint32_t              textEnd,
    _Out_ __NextSegment_t*      nextOut)
{
    uint32_t usable = __UsableWindow(record, NetTcpSequenceDistance(record->SendUnacknowledged, record->SendNext));
    uint32_t remaining = NetTcpSequenceDistance(record->SendNext, textEnd);
    uint32_t length = remaining;
    bool     hasFin;

    if (record->SendEnd == NET_TCP_SEND_END_FIN_SENT) {
        return false;
    }
    if (length > record->SendMss) {
        length = record->SendMss;
    }
    if (length > usable) {
        length = usable;
    }
    hasFin = record->SendEnd == NET_TCP_SEND_END_FIN_DUE && length == remaining && usable > length;
    if (length == 0 && !hasFin) {
        return false;
    }
    if (!hasFin && length < record->SendMss &&
        (record->SendUnacknowledged != record->SendNext ||
         (length < remaining && length < record->MaxSendWindow / NET_TCP_SEND_WINDOW_DIVISOR))) {
        return false;
    }
    nextOut->Sequence = record->SendNext;
    nextOut->TextLength = length;
    nextOut->Flags = NET_TCP_FLAG_ACK | (hasFin ? NET_TCP_FLAG_FIN : 0);
    if (length != 0 && length == remaining) {
        nextOut->Flags |= NET_TCP_FLAG_PSH;
    }
    nextOut->Send = NET_TCP_SEGMENT_SEND_FIRST;
    return true;
}

// Asks the send buffer for the place of the text of a segment, counted from
// SND.UNA. Returns OS_EOK, the error of SendSpans, or OS_EPROTOCOL for spans
// that do not hold exactly the text.
static oserr_t
__TakeSpans(
    _In_    NetTcpRecord_t*        record,
    _In_    const __NextSegment_t* next,
    _InOut_ NetTcpSegment_t*       values)
{
    uint32_t total = 0;
    uint32_t i;
    oserr_t  oserr;

    oserr = record->Handlers.SendSpans(record->Handlers.Context,
                                       NetTcpSequenceDistance(record->SendUnacknowledged, next->Sequence),
                                       next->TextLength, values->Spans, &values->SpanCount);
    if (oserr != OS_EOK) {
        WARNING("NET-TCP: the send buffer of a socket is broken: %u", oserr);
        return oserr;
    }
    if (values->SpanCount > NET_TCP_MAX_SPANS) {
        WARNING("NET-TCP: the send buffer of a socket gave %u spans", values->SpanCount);
        return OS_EPROTOCOL;
    }
    for (i = 0; i < values->SpanCount; i++) {
        total += values->Spans[i].Length;
    }
    if (total != next->TextLength) {
        WARNING("NET-TCP: the send buffer of a socket gave %u bytes for %u", total, next->TextLength);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

// Moves the send variables past a segment that left, or that the output
// engine refused and that counts as lost: ResendNext for a segment sent
// again, SendNext for new sequence numbers, with the FIN state when it
// carried the FIN. A probe that repeats what is at SND.UNA moves nothing,
// since a peer without room does not keep it. Sequence numbers that were
// sent twice give no round trip sample, so the timing of a segment ends
// (Karn's rule).
static void
__AdvanceSent(
    _In_ NetTcp_t*              tcp,
    _In_ NetTcpRecord_t*        record,
    _In_ const __NextSegment_t* next)
{
    uint32_t length = next->TextLength + ((next->Flags & NET_TCP_FLAG_FIN) != 0 ? 1 : 0);

    if (next->Send != NET_TCP_SEGMENT_SEND_FIRST) {
        if (next->Send == NET_TCP_SEGMENT_SEND_AGAIN) {
            record->ResendNext = NetTcpSequenceAdd(record->ResendNext, length);
        }
        record->TimedSince = NET_TIME_NONE;
        tcp->Stats.BytesResent += next->TextLength;
        return;
    }
    tcp->Stats.BytesSent += next->TextLength;
    if ((next->Flags & NET_TCP_FLAG_FIN) != 0) {
        // The FIN takes one sequence number (RFC 9293 section 3.4), once.
        record->SendEnd = NET_TCP_SEND_END_FIN_SENT;
        record->FinSequence = NetTcpSequenceAdd(next->Sequence, next->TextLength);
    }
    record->SendNext = NetTcpSequenceAdd(record->SendNext, length);
}

// Notes why a record stopped sending while it had more to send. The end of any
// segment of the module ends a block for want of room (__WakeBlocked), and the
// end of a segment of the record ends the two others. That can fail to come:
// the segments may be dropped, or other senders may have filled the adapter
// while this module has nothing on its way. So a blocked record always has a
// retransmission deadline as well, which tries again also when nothing of the
// record is in flight.
static void
__BlockSend(
    _In_ NetTcp_t*            tcp,
    _In_ uint32_t             slot,
    _In_ enum NetTcpSendBlock block,
    _In_ uint64_t             now)
{
    tcp->Records[slot].SendBlock = block;
    if (block == NET_TCP_SEND_BLOCK_NO_ROOM) {
        tcp->RecordsBlocked++;
        tcp->Stats.SendsHeldBack++;
    }
    NetTcpStartRetransmit(tcp, slot, now);
}

// Stops counting the block of the last run of a record, which is found again
// if it still holds.
static void
__ClearBlock(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record)
{
    if (record->SendBlock == NET_TCP_SEND_BLOCK_NO_ROOM) {
        tcp->RecordsBlocked--;
    }
    record->SendBlock = NET_TCP_SEND_BLOCK_NONE;
}

// Reads the send buffer of a record before it sends: SendLength once, which
// must count at least the bytes in flight (design section 1, "Trust").
// Bytes past a FIN that was sent are never sent, which __NextNew sees.
// Returns true with the end of the text in textEndOut, or false after the
// connection was reset.
static bool
__ReadSendBuffer(
    _In_  NetTcp_t* tcp,
    _In_  uint32_t  slot,
    _In_  uint64_t  now,
    _Out_ uint32_t* textEndOut)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint32_t        length;
    oserr_t         oserr;

    oserr = record->Handlers.SendLength(record->Handlers.Context, &length);
    if (oserr != OS_EOK) {
        WARNING("NET-TCP: the send buffer of a socket is broken: %u", oserr);
        NetTcpAbortConnection(tcp, slot, oserr, now);
        return false;
    }
    if (length < __TextInFlight(record)) {
        WARNING("NET-TCP: the send buffer of a socket holds %u bytes, %u are in flight", length,
                __TextInFlight(record));
        NetTcpAbortConnection(tcp, slot, OS_EPROTOCOL, now);
        return false;
    }
    *textEndOut = NetTcpSequenceAdd(record->SendUnacknowledged, length);
    return true;
}

// What became of a data segment in __SendSegment.
enum __SendResult {
    // It left, or it waits for the link address of the next hop.
    __SEND_TAKEN,
    // The output engine refused it for another reason than room. It counts as lost,
    // like a SYN, and the retransmission deadline sends it again.
    __SEND_LOST,
    // No room was free. Nothing moved, and the record is blocked.
    __SEND_BLOCKED,
    // The send buffer failed, and the connection was reset.
    __SEND_ABORTED
};

// Sends one picked data segment with its text from SendSpans. Afterwards the
// retransmission deadline runs. A persist deadline becomes one for segments
// when the window of the peer is open, since the segment then waits for its
// acknowledgment like any other.
static enum __SendResult
__SendSegment(
    _In_ NetTcp_t*              tcp,
    _In_ uint32_t               slot,
    _In_ const __NextSegment_t* next,
    _In_ uint64_t               now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    NetTcpSegment_t values;
    oserr_t         oserr;

    __InitRecordSegment(record, &values);
    values.Sequence = next->Sequence;
    values.TextLength = next->TextLength;
    values.Flags = next->Flags;
    if (next->TextLength != 0) {
        oserr = __TakeSpans(record, next, &values);
        if (oserr != OS_EOK) {
            NetTcpAbortConnection(tcp, slot, oserr, now);
            return __SEND_ABORTED;
        }
    }
    oserr = __SubmitRecordSegment(tcp, slot, &values, now);
    if (oserr == OS_EBUSY) {
        __BlockSend(tcp, slot, NET_TCP_SEND_BLOCK_NO_ROOM, now);
        return __SEND_BLOCKED;
    }

    // With nothing in flight, a deadline for segments can only be left from a
    // block. The segment gets a full retransmission time of its own.
    if (record->SendUnacknowledged == record->SendNext && record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS) {
        NetTcpStopRetransmit(tcp, slot);
    }
    __AdvanceSent(tcp, record, next);
    if (record->SendWindow != 0) {
        NetTcpEndPersist(tcp, slot, now);
    }
    NetTcpStartRetransmit(tcp, slot, now);
    record->LastDataSent = now;
    if (oserr != OS_EOK && oserr != OS_EINPROGRESS) {
        return __SEND_LOST;
    }

    if (next->Send == NET_TCP_SEGMENT_SEND_FIRST) {
        __TimeSegment(record, NetTcpSequenceAdd(record->SendNext, (uint32_t)-1), now);
    }
    if (oserr == OS_EINPROGRESS) {
        record->SendBlock = NET_TCP_SEND_BLOCK_NEIGHBOR;
        tcp->Stats.DataSegmentsCopied++;
    }
    return __SEND_TAKEN;
}

uint32_t
NetTcpOutput(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t*   record = &tcp->Records[slot];
    __NextSegment_t   next;
    enum __SendResult result;
    bool              hadNoRoom = record->SendBlock == NET_TCP_SEND_BLOCK_NO_ROOM;
    uint32_t          textEnd;
    uint32_t          sent = 0;

    if (!NetTcpHasBuffers(record) || !__SendsData(record->State)) {
        return 0;
    }
    __ClearBlock(tcp, record);
    if (record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED) {
        __BlockSend(tcp, slot, NET_TCP_SEND_BLOCK_NEIGHBOR, now);
        return 0;
    }
    if (!__ReadSendBuffer(tcp, slot, now, &textEnd)) {
        return 0;
    }
    NetTcpCongestionRestartIdle(tcp, record, now);

    for (;;) {
        // What is to be sent again comes first, then new bytes.
        if (record->ResendNext != record->ResendEnd) {
            if (!__NextResend(record, textEnd, &next)) {
                break;
            }
        } else if (!__NextNew(record, textEnd, &next)) {
            break;
        }
        if (record->DataSegmentsInFlight >= tcp->Config.MaxSegmentsPerConnection) {
            __BlockSend(tcp, slot, NET_TCP_SEND_BLOCK_SEGMENTS, now);
            break;
        }
        result = __SendSegment(tcp, slot, &next, now);
        if (result == __SEND_BLOCKED) {
            break;
        }
        if (result == __SEND_ABORTED) {
            return 0;
        }
        if (result == __SEND_TAKEN) {
            sent++;
        }
        if (record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED) {
            break;
        }
    }
    if (hadNoRoom && sent != 0) {
        tcp->LastUnblocked = slot;
    }

    // Bytes or the FIN still wait. When nothing is in flight and nothing
    // blocked the send, the window of the peer held them back, and only a
    // probe or the override of silly window avoidance can move on (RFC 9293
    // section 3.8.6.1). An acknowledgment that opens the window ends the
    // timer. Bytes in flight have their own deadline, and a blocked record is
    // marked again when its block ends (enum NetTcpSendBlock).
    if (record->SendUnacknowledged == record->SendNext && record->SendBlock == NET_TCP_SEND_BLOCK_NONE &&
        (textEnd != record->SendNext || record->SendEnd == NET_TCP_SEND_END_FIN_DUE)) {
        NetTcpStartPersist(tcp, slot, now);
    }
    return sent;
}

// Picks the window probe of the persist timer. With a window of zero it is
// one byte past the window: the byte at SND.UNA, sent again when it is in
// flight (a probe or bytes that the window closed on), or a new one, or the
// FIN when no byte is left (RFC 9293 section 3.8.6.1). A peer without room
// drops the byte, so it is sent again when the window opens (__ProcessAck in
// input.c). With a window too small for silly window avoidance it is what
// the windows take, at most one SendMss (the override of RFC 9293 section
// 3.8.6.2.1). Returns false when nothing waits.
static bool
__NextProbe(
    _In_  const NetTcpRecord_t* record,
    _In_  uint32_t              textEnd,
    _Out_ __NextSegment_t*      nextOut)
{
    uint32_t remaining = NetTcpSequenceDistance(record->SendNext, textEnd);
    uint32_t usable;
    uint32_t length;
    bool     hasFin;

    if (record->SendWindow == 0 && record->SendUnacknowledged != record->SendNext) {
        nextOut->Sequence = record->SendUnacknowledged;
        nextOut->Send = NET_TCP_SEGMENT_SEND_PROBE;
        if (record->SendEnd == NET_TCP_SEND_END_FIN_SENT && record->FinSequence == record->SendUnacknowledged) {
            nextOut->TextLength = 0;
            nextOut->Flags = NET_TCP_FLAG_ACK | NET_TCP_FLAG_FIN;
        } else {
            nextOut->TextLength = 1;
            nextOut->Flags = NET_TCP_FLAG_ACK;
        }
        return true;
    }
    if (record->SendEnd == NET_TCP_SEND_END_FIN_SENT) {
        return false;
    }
    if (record->SendWindow == 0) {
        length = remaining != 0 ? 1 : 0;
        hasFin = remaining == 0 && record->SendEnd == NET_TCP_SEND_END_FIN_DUE;
    } else {
        // The override only runs while the window is smaller than a segment
        // and than the bytes that wait, so it never carries the FIN, which
        // follows through NetTcpOutput.
        usable = __UsableWindow(record, NetTcpSequenceDistance(record->SendUnacknowledged, record->SendNext));
        length = remaining < usable ? remaining : usable;
        if (length > record->SendMss) {
            length = record->SendMss;
        }
        hasFin = false;
    }
    if (length == 0 && !hasFin) {
        return false;
    }
    nextOut->Sequence = record->SendNext;
    nextOut->TextLength = length;
    nextOut->Flags = NET_TCP_FLAG_ACK | (hasFin ? NET_TCP_FLAG_FIN : 0);
    if (length != 0 && length == remaining) {
        nextOut->Flags |= NET_TCP_FLAG_PSH;
    }
    nextOut->Send = NET_TCP_SEGMENT_SEND_FIRST;
    return true;
}

uint32_t
NetTcpSendProbe(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t*   record = &tcp->Records[slot];
    __NextSegment_t   next;
    enum __SendResult result;
    uint32_t          textEnd;

    if (!NetTcpHasBuffers(record) || !__SendsData(record->State)) {
        return 0;
    }
    __ClearBlock(tcp, record);
    if (record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED) {
        __BlockSend(tcp, slot, NET_TCP_SEND_BLOCK_NEIGHBOR, now);
        return 0;
    }
    if (!__ReadSendBuffer(tcp, slot, now, &textEnd) || !__NextProbe(record, textEnd, &next)) {
        return 0;
    }
    result = __SendSegment(tcp, slot, &next, now);
    if (result == __SEND_BLOCKED || result == __SEND_ABORTED) {
        return 0;
    }
    tcp->Stats.WindowProbes++;
    return result == __SEND_TAKEN ? 1 : 0;
}

/**
 * Replies to received segments.
 */

bool
NetTcpTakeReplyToken(
    _In_ NetTcp_t* tcp,
    _In_ uint64_t  now)
{
    uint64_t elapsed;

    // The credit grows with the time since the last call, up to the
    // capacity. Time that passes while the bucket is full is not saved up.
    if (now > tcp->ReplyCreditTime) {
        elapsed = now - tcp->ReplyCreditTime;
        if (elapsed >= tcp->ReplyCapacity - tcp->ReplyCredit) {
            tcp->ReplyCredit = tcp->ReplyCapacity;
        } else {
            tcp->ReplyCredit += elapsed;
        }
        tcp->ReplyCreditTime = now;
    }

    if (tcp->ReplyCredit < tcp->ReplyInterval) {
        tcp->Stats.RepliesLimited++;
        return false;
    }
    tcp->ReplyCredit -= tcp->ReplyInterval;
    return true;
}

void
NetTcpReplyReset(
    _In_ NetTcp_t*                  tcp,
    _In_ uint64_t                   now,
    _In_ const NetIpv4Header_t*     header,
    _In_ const NetTcpSegmentInfo_t* segment)
{
    NetOutputTarget_t target;
    NetTcpSegment_t   values;
    uint32_t          length;
    oserr_t           oserr;

    // A reset is never answered, or two hosts could reset each other
    // forever (RFC 9293 section 3.10.7.1).
    if ((segment->Flags & NET_TCP_FLAG_RST) != 0) {
        return;
    }
    if (!NetTcpTakeReplyToken(tcp, now)) {
        return;
    }

    memset(&values, 0, sizeof(values));
    values.SourcePort = segment->DestinationPort;
    values.DestinationPort = segment->SourcePort;
    if ((segment->Flags & NET_TCP_FLAG_ACK) != 0) {
        // <SEQ=SEG.ACK><CTL=RST>
        values.Sequence = segment->Acknowledgment;
        values.Flags = NET_TCP_FLAG_RST;
    } else {
        // <SEQ=0><ACK=SEG.SEQ+SEG.LEN><CTL=RST,ACK>. SEG.LEN counts the text
        // and one each for SYN and FIN.
        length = segment->TextLength;
        length += (segment->Flags & NET_TCP_FLAG_SYN) != 0 ? 1 : 0;
        length += (segment->Flags & NET_TCP_FLAG_FIN) != 0 ? 1 : 0;
        values.Acknowledgment = NetTcpSequenceAdd(segment->Sequence, length);
        values.Flags = NET_TCP_FLAG_RST | NET_TCP_FLAG_ACK;
    }

    // The reset goes back the way the segment came, from the address it was
    // sent to. IPv4 only hands over segments for an address of the arrival
    // interface.
    memset(&target, 0, sizeof(target));
    target.Destination = header->Source;
    target.HasSource = true;
    target.Source = header->Destination;
    target.HasInterface = true;
    target.Interface = header->Interface;
    target.Broadcast = NET_OUTPUT_BROADCAST_DENIED;
    oserr = __SubmitSegment(tcp, &values, &target, __COOKIE_NO_RECORD, now);
    if (oserr != OS_EOK && oserr != OS_EINPROGRESS) {
        // The peer sends again and gets the reset then.
        return;
    }
    tcp->Stats.ResetsSent++;
}

/**
 * Acknowledgments.
 */

void
NetTcpMarkPass(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint32_t  work)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (record->PassWork == 0) {
        record->PassNext = tcp->PassFirst;
        tcp->PassFirst = slot;
    }
    record->PassWork |= work;
}

void
NetTcpMarkChallengeAck(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    // RFC 5961 section 7 asks for a limit, so that the acknowledgments cannot
    // be used to flood a peer or to probe the window with spoofed segments.
    if (!NetTcpTakeReplyToken(tcp, now)) {
        return;
    }
    tcp->Stats.ChallengeAcks++;
    NetTcpMarkPass(tcp, slot, NET_TCP_PASS_ACK_NOW);
}

// Asks ReceiveSpace for the free room of the receive buffer, at most the
// largest window that fits the header without window scaling.
static oserr_t
__ReadReceiveSpace(
    _In_  NetTcpRecord_t* record,
    _Out_ uint32_t*       spaceOut)
{
    uint32_t space;
    oserr_t  oserr;

    oserr = record->Handlers.ReceiveSpace(record->Handlers.Context, &space);
    if (oserr != OS_EOK) {
        WARNING("NET-TCP: the receive buffer of a socket is broken: %u", oserr);
        return oserr;
    }
    *spaceOut = space < NET_TCP_MAX_WINDOW ? space : NET_TCP_MAX_WINDOW;
    return OS_EOK;
}

oserr_t
NetTcpStartReceiveWindow(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record)
{
    uint32_t space;
    oserr_t  oserr;

    oserr = __ReadReceiveSpace(record, &space);
    if (oserr != OS_EOK) {
        return oserr;
    }
    // The buffer of a new connection is empty, so its free room is its size.
    record->ReceiveWindow = space;
    record->ReceiveBufferSize = space;
    return OS_EOK;
}

oserr_t
NetTcpUpdateReceiveWindow(
    _In_  NetTcp_t*       tcp,
    _In_  NetTcpRecord_t* record,
    _Out_ bool*           movedOut)
{
    uint32_t space;
    uint32_t step;
    oserr_t  oserr;

    *movedOut = false;
    if (!NetTcpHasBuffers(record)) {
        return OS_EOK;
    }
    oserr = __ReadReceiveSpace(record, &space);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // RFC 9293 section 3.8.6.2.2: the right edge stays where it is until it
    // can move by a full segment or by half the buffer, whichever is
    // smaller. Less room than the window has keeps the window, since the
    // right edge never moves left (RFC 9293 section 3.8.6.2.1).
    step = record->ReceiveBufferSize / NET_TCP_RECEIVE_WINDOW_DIVISOR;
    if (record->LocalMss < step) {
        step = record->LocalMss;
    }
    if (space <= record->ReceiveWindow || space - record->ReceiveWindow < step) {
        return OS_EOK;
    }
    record->ReceiveWindow = space;
    *movedOut = true;
    return OS_EOK;
}

// Tells if a record may send a plain acknowledgment: it has the SYN of its
// peer and has answered it.
static bool
__CanAcknowledge(
    _In_ const NetTcpRecord_t* record)
{
    if (record->SocketState == NET_TCP_SOCKET_WAITING || record->SocketState == NET_TCP_SOCKET_OFFERED) {
        return false;
    }
    return record->State != NET_TCP_STATE_CLOSED && record->State != NET_TCP_STATE_LISTEN &&
           record->State != NET_TCP_STATE_SYN_SENT;
}

// Lets an acknowledgment go within the delayed acknowledgment time, together
// with what comes until then. A deadline that runs already is kept.
static void
__DelayAck(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (record->AckDeadline == NET_TIME_NONE) {
        record->AckDeadline = now + tcp->Config.DelayedAckNanoseconds;
        NetTcpUpdateTimer(tcp, slot);
    }
}

// Sends a plain acknowledgment of a record now, with the values it has, and
// clears AckDeadline. When it cannot leave, the deadline is set again: for want
// of room, and while a segment of the record waits for the link address. A
// segment that waits is not written again, so the acknowledgment that follows
// it brings the newest values. A segment that is refused for another reason is
// lost, and the peer sends again when it misses the acknowledgment.
static void
__SendPlainAck(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    NetTcpSegment_t values;
    oserr_t         oserr;

    record->AckDeadline = NET_TIME_NONE;
    if (!__CanAcknowledge(record)) {
        return;
    }
    if (record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED) {
        __DelayAck(tcp, slot, now);
        return;
    }

    __InitRecordSegment(record, &values);
    values.Sequence = __AcknowledgmentSequence(record);
    oserr = __SubmitRecordSegment(tcp, slot, &values, now);
    if (oserr == OS_EBUSY || oserr == OS_EINPROGRESS) {
        __DelayAck(tcp, slot, now);
    }
}

// Does the work that the pass marked for one record. See NetTcpOnPassEnd for
// the order and why.
static void
__EndPass(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint32_t  work,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint64_t        generation = NetTcpGetGeneration(tcp, slot);
    bool            moved = false;
    uint32_t        sent = 0;
    oserr_t         oserr;

    // Every segment of this pass carries the window read here. A WINDOW
    // mark next to a delayed acknowledgment reads nothing, since the delayed
    // acknowledgment reads the window when it goes.
    if (__CanAcknowledge(record) &&
        ((work & (NET_TCP_PASS_ACK_NOW | NET_TCP_PASS_SEND | NET_TCP_PASS_PROBE)) != 0 ||
         (work & (NET_TCP_PASS_WINDOW | NET_TCP_PASS_ACK_DELAYED)) == NET_TCP_PASS_WINDOW)) {
        oserr = NetTcpUpdateReceiveWindow(tcp, record, &moved);
        if (oserr != OS_EOK) {
            NetTcpAbortConnection(tcp, slot, oserr, now);
            return;
        }
    }

    // A probe only goes while the persist timer still holds. An
    // acknowledgment of the same pass that opened the window ended it, and
    // the output sends instead.
    if ((work & NET_TCP_PASS_PROBE) != 0 && record->RetransmitUse == NET_TCP_RETRANSMIT_PERSIST) {
        sent = NetTcpSendProbe(tcp, slot, now);
    } else if ((work & (NET_TCP_PASS_SEND | NET_TCP_PASS_PROBE)) != 0) {
        sent = NetTcpOutput(tcp, slot, now);
    }
    if (!NetTcpIsCurrent(tcp, slot, generation) || record->State == NET_TCP_STATE_CLOSED) {
        return;
    }

    // A data segment of this pass carries the acknowledgment and the window,
    // so no plain acknowledgment is needed, also not a delayed one.
    if (sent != 0) {
        record->AckDeadline = NET_TIME_NONE;
        return;
    }
    if ((work & NET_TCP_PASS_ACK_NOW) != 0) {
        __SendPlainAck(tcp, slot, now);
    } else if ((work & NET_TCP_PASS_ACK_DELAYED) != 0) {
        __DelayAck(tcp, slot, now);
    } else if ((work & NET_TCP_PASS_WINDOW) != 0 && moved) {
        tcp->Stats.WindowUpdates++;
        __SendPlainAck(tcp, slot, now);
    }
}

void
NetTcpOnPassEnd(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetTcp_t*       tcp = context;
    NetTcpRecord_t* record;
    uint32_t        work;
    uint32_t        slot;

    // Each marked record does its work once, so all segments of a connection
    // in this pass cost at most one acknowledgment (M9 of the design), and
    // its send buffer is read once.
    while (tcp->PassFirst != NET_SLOT_NONE) {
        slot = tcp->PassFirst;
        record = &tcp->Records[slot];
        tcp->PassFirst = record->PassNext;
        record->PassNext = NET_SLOT_NONE;
        work = record->PassWork;
        record->PassWork = 0;
        if (tcp->State != NET_TCP_MODULE_RUNNING) {
            continue;
        }
        __EndPass(tcp, slot, work, now);
    }
}
