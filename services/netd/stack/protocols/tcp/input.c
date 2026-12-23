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
 * Received TCP segments: the checks of the header, then the steps of RFC 9293
 * section 3.10.7 with the rules of RFC 5961.
 *
 *   3.10.7.1  no record                     __ReceiveNoRecord
 *   3.10.7.2  LISTEN                        __ReceiveListen
 *             before the SYN-ACK was sent   __ReceiveWaiting
 *   3.10.7.3  SYN-SENT                      __ReceiveSynSent
 *   3.10.7.4  every other state             __ReceiveSynchronized, which
 *             runs the steps in the order of the RFC: sequence number, RST,
 *             SYN, ACK, text, FIN. URG is ignored (RFC 6093).
 *
 * The text step copies text inside the window from the packet straight into
 * the receive buffer. Text at RCV.NXT is made readable at once, together
 * with every held range that joins it. Text ahead of RCV.NXT is held
 * (assembly.c) until the gap before it closes. The packet is released only
 * after the steps, so it is still there to copy from.
 * Acknowledgments are not sent from here. A segment marks its record, and
 * the record decides once at the end of the pass (output.c).
 */

#include "tcp-private.h"
#include "../../base/packet/checksum.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <string.h>

// The result of a step: the segment was processed (__TAKEN), it goes on to
// the next step (__NEXT), or it was dropped for one of enum NetTcpDrop.
#define __TAKEN ((uint32_t)NET_TCP_DROP_COUNT)
#define __NEXT  ((uint32_t)NET_TCP_DROP_COUNT + 1)

/**
 * @brief A received segment as the steps see it.
 */
typedef struct __Segment {
    const NetIpv4Header_t* Ip;
    // The packet of the segment, and the offset of its text in it.
    const NetPacketRef_t*  Packet;
    uint32_t               TextOffset;
    NetTcpSegmentInfo_t    Info;
    // Local is the destination of the segment and remote its source.
    NetPortTuple_t         Tuple;
    // SEG.LEN: the text, and one each for SYN and FIN.
    uint32_t               Length;
} __Segment_t;

static bool
__HasFlag(
    _In_ const __Segment_t* segment,
    _In_ uint8_t            flag)
{
    return (segment->Info.Flags & flag) != 0;
}

/**
 * Checks of the header.
 */

// Verifies the checksum over the pseudo-header and the whole segment. Uses
// the result of the adapter when there is one, like UDP. Returns OS_EOK for a
// valid checksum, OS_EPROTOCOL for a mismatch, or a logged packet-layer
// error. Unlike UDP, a zero checksum field is an ordinary value.
static oserr_t
__CheckChecksum(
    _In_ NetTcp_t*              tcp,
    _In_ const NetPacketRef_t*  packet,
    _In_ const NetIpv4Header_t* header)
{
    NetPacketContext_t*          packets = tcp->Services.Packets;
    NetPacketMetadata_t          metadata;
    const NetPacketLayerRange_t* network;
    NetChecksum_t                checksum;
    bool                         adapterSum;
    oserr_t                      oserr;

    oserr = NetPacketGetMetadata(packets, packet, &metadata);
    if (oserr != OS_EOK) {
        ERROR("NET-TCP: reading the metadata of a segment failed: %u", oserr);
        return oserr;
    }
    if ((metadata.ReceiveChecksum.Flags & NET_RECEIVE_CHECKSUM_VERIFIED) != 0) {
        return OS_EOK;
    }

    // The sum of the adapter starts where the IPv4 range starts, and is
    // narrowed to the segment. The pseudo-header goes in after it, while no
    // odd byte is pending.
    network = &metadata.Layers[NET_PACKET_LAYER_NETWORK];
    adapterSum = (metadata.ReceiveChecksum.Flags & NET_RECEIVE_CHECKSUM_COMPLETE) != 0;
    if (adapterSum) {
        oserr = NetChecksumInitFromReceive(packets, packet, metadata.ReceiveChecksum.Sum, network->Offset,
                                           header->PayloadOffset, header->PayloadLength, &checksum);
        if (oserr != OS_EOK) {
            ERROR("NET-TCP: narrowing the adapter's sum to a segment failed: %u", oserr);
            return oserr;
        }
    } else {
        NetChecksumInit(&checksum);
    }

    oserr = NetChecksumAddPseudoIpv4(&checksum, header->Source.Bytes, header->Destination.Bytes,
                                     NET_IP_PROTOCOL_TCP, header->PayloadLength);
    if (oserr != OS_EOK) {
        ERROR("NET-TCP: summing the pseudo-header of a segment failed: %u", oserr);
        return oserr;
    }
    if (!adapterSum) {
        oserr = NetChecksumAddPacket(packets, packet, header->PayloadOffset, header->PayloadLength, &checksum);
        if (oserr != OS_EOK) {
            ERROR("NET-TCP: summing a segment failed: %u", oserr);
            return oserr;
        }
    }
    return NetChecksumIsValid(&checksum) ? OS_EOK : OS_EPROTOCOL;
}

// Reads the header and the options of a segment (RFC 9293 section 3.1).
// Returns __TAKEN, or the reason to drop it.
static uint32_t
__ReadSegment(
    _In_  NetTcp_t*              tcp,
    _In_  const NetPacketRef_t*  packet,
    _In_  const NetIpv4Header_t* header,
    _Out_ __Segment_t*           segmentOut)
{
    NetTcpSegmentInfo_t* info = &segmentOut->Info;
    uint8_t              raw[NET_TCP_MAX_HEADER_SIZE];
    uint32_t             headerLength;
    oserr_t              oserr;

    if (header->PayloadLength < NET_TCP_HEADER_SIZE) {
        return NET_TCP_DROP_LENGTH;
    }
    oserr = NetPacketCopyTo(tcp->Services.Packets, packet, header->PayloadOffset, NET_TCP_HEADER_SIZE, raw,
                            sizeof(raw));
    if (oserr != OS_EOK) {
        ERROR("NET-TCP: reading the header of a segment failed: %u", oserr);
        return NET_TCP_DROP_INTERNAL;
    }

    // The data offset counts 32-bit words and covers the options.
    headerLength = (uint32_t)(raw[NET_TCP_OFFSET_DATA_OFFSET] >> 4) * 4;
    if (headerLength < NET_TCP_HEADER_SIZE || headerLength > header->PayloadLength) {
        return NET_TCP_DROP_LENGTH;
    }
    if (headerLength > NET_TCP_HEADER_SIZE) {
        oserr = NetPacketCopyTo(tcp->Services.Packets, packet, header->PayloadOffset + NET_TCP_HEADER_SIZE,
                                headerLength - NET_TCP_HEADER_SIZE, &raw[NET_TCP_HEADER_SIZE],
                                sizeof(raw) - NET_TCP_HEADER_SIZE);
        if (oserr != OS_EOK) {
            ERROR("NET-TCP: reading the options of a segment failed: %u", oserr);
            return NET_TCP_DROP_INTERNAL;
        }
    }

    memset(segmentOut, 0, sizeof(*segmentOut));
    segmentOut->Ip = header;
    segmentOut->Packet = packet;
    segmentOut->TextOffset = header->PayloadOffset + headerLength;
    info->SourcePort = DDKReadBe16(&raw[NET_TCP_OFFSET_SOURCE_PORT]);
    info->DestinationPort = DDKReadBe16(&raw[NET_TCP_OFFSET_DESTINATION_PORT]);
    info->Sequence = DDKReadBe32(&raw[NET_TCP_OFFSET_SEQUENCE]);
    info->Acknowledgment = DDKReadBe32(&raw[NET_TCP_OFFSET_ACKNOWLEDGMENT]);
    info->Flags = raw[NET_TCP_OFFSET_FLAGS];
    info->Window = DDKReadBe16(&raw[NET_TCP_OFFSET_WINDOW]);
    info->HeaderLength = headerLength;
    info->TextLength = header->PayloadLength - headerLength;
    if (!NetTcpReadOptions(&raw[NET_TCP_HEADER_SIZE], headerLength - NET_TCP_HEADER_SIZE, info)) {
        tcp->Stats.BadOptions++;
    }

    segmentOut->Length = info->TextLength;
    segmentOut->Length += (info->Flags & NET_TCP_FLAG_SYN) != 0 ? 1 : 0;
    segmentOut->Length += (info->Flags & NET_TCP_FLAG_FIN) != 0 ? 1 : 0;
    segmentOut->Tuple.LocalAddress = header->Destination;
    segmentOut->Tuple.LocalPort = info->DestinationPort;
    segmentOut->Tuple.RemoteAddress = header->Source;
    segmentOut->Tuple.RemotePort = info->SourcePort;
    return __TAKEN;
}

// Takes the SYN off a segment whose SYN was handled already: the sequence
// number moves past it and SEG.LEN shrinks by one.
static void
__StripSyn(
    _InOut_ __Segment_t* segment)
{
    segment->Info.Flags &= (uint8_t)~NET_TCP_FLAG_SYN;
    segment->Info.Sequence = NetTcpSequenceAdd(segment->Info.Sequence, 1);
    segment->Length--;
}

/**
 * RFC 9293 section 3.10.7.1: no record.
 */

static uint32_t
__ReceiveNoRecord(
    _In_ NetTcp_t*          tcp,
    _In_ uint64_t           now,
    _In_ const __Segment_t* segment)
{
    // A reset is dropped. Anything else gets a reset, which
    // NetTcpReplyReset builds as the RFC asks.
    NetTcpReplyReset(tcp, now, segment->Ip, &segment->Info);
    return NET_TCP_DROP_NO_SOCKET;
}

/**
 * RFC 9293 section 3.10.7.2: LISTEN.
 */

static uint32_t
__ReceiveListen(
    _In_ NetTcp_t*          tcp,
    _In_ uint32_t           listener,
    _In_ uint64_t           now,
    _In_ const __Segment_t* segment)
{
    uint32_t slot;
    oserr_t  oserr;

    // First, an incoming RST is ignored.
    if (__HasFlag(segment, NET_TCP_FLAG_RST)) {
        return NET_TCP_DROP_LISTEN;
    }
    // Second, an ACK is bad in LISTEN and gets <SEQ=SEG.ACK><CTL=RST>.
    if (__HasFlag(segment, NET_TCP_FLAG_ACK)) {
        NetTcpReplyReset(tcp, now, segment->Ip, &segment->Info);
        return NET_TCP_DROP_LISTEN;
    }
    // Third, a SYN. Nothing else reaches a listener.
    if (!__HasFlag(segment, NET_TCP_FLAG_SYN)) {
        return NET_TCP_DROP_LISTEN;
    }

    // The connection waits for the layer before anything is answered (design
    // section 5). A SYN that does not fit is dropped silently, and the peer
    // sends it again.
    oserr = NetTcpTakeIncoming(tcp, listener, &segment->Tuple, &segment->Info, now, &slot);
    if (oserr == OS_EOVERFLOW) {
        return NET_TCP_DROP_BACKLOG;
    }
    if (oserr != OS_EOK) {
        return NET_TCP_DROP_NO_RECORD;
    }
    if (segment->Info.TextLength != 0) {
        tcp->Stats.TextNotTaken++;
    }
    tcp->Stats.PassiveOpens++;

    // The record is complete before the layer hears of it, since the event
    // may hand it out or refuse it.
    NetTcpRaiseEvent(tcp, listener, now, NET_TCP_EVENT_INCOMING, OS_EOK);
    return __TAKEN;
}

/**
 * An incoming connection that waits for the layer. It has sent nothing yet,
 * so it answers nothing.
 */

static uint32_t
__ReceiveWaiting(
    _In_ NetTcp_t*          tcp,
    _In_ uint32_t           slot,
    _In_ const __Segment_t* segment)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    // The peer gave its connect up. Its reset carries the next sequence
    // number after its SYN.
    if (__HasFlag(segment, NET_TCP_FLAG_RST)) {
        if (segment->Info.Sequence != record->ReceiveNext) {
            return NET_TCP_DROP_WAITING;
        }
        tcp->Stats.ResetsReceived++;
        NetTcpFreeRecord(tcp, slot);
        return __TAKEN;
    }

    // The SYN again, because the peer heard nothing yet. It changes nothing.
    if (__HasFlag(segment, NET_TCP_FLAG_SYN) && segment->Info.Sequence == record->InitialReceiveSequence) {
        return __TAKEN;
    }
    return NET_TCP_DROP_WAITING;
}

/**
 * RFC 9293 section 3.10.7.3: SYN-SENT.
 */

// Takes the window of a segment (RFC 9293 section 3.10.7.4, ESTABLISHED,
// "update the send window"), and the largest window for RFC 5961 section 5.2.
static void
__TakeSendWindow(
    _In_ NetTcpRecord_t*    record,
    _In_ const __Segment_t* segment)
{
    record->SendWindow = segment->Info.Window;
    record->SendWindowSequence = segment->Info.Sequence;
    record->SendWindowAcknowledgment = segment->Info.Acknowledgment;
    if (record->SendWindow > record->MaxSendWindow) {
        record->MaxSendWindow = record->SendWindow;
    }
}

// Takes a round trip sample when the acknowledgment covers the timed SYN or
// FIN (RFC 6298 section 2). A segment sent twice is never timed: the
// retransmission clears TimedSince, and __WriteSegment starts no timing while
// Retries is set (Karn's rule).
static void
__TakeRoundTrip(
    _In_ NetTcp_t*          tcp,
    _In_ NetTcpRecord_t*    record,
    _In_ uint64_t           now,
    _In_ const __Segment_t* segment)
{
    if (record->TimedSince == NET_TIME_NONE ||
        !NetTcpSequenceIsAfter(segment->Info.Acknowledgment, record->TimedSequence)) {
        return;
    }
    if (now >= record->TimedSince) {
        NetTcpAddRoundTrip(tcp, record, now - record->TimedSince);
    }
    record->TimedSince = NET_TIME_NONE;
}

// Tells if a record is still the same connection and was not ended by a
// step, for example by a broken buffer in the text step.
static bool
__IsLive(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  generation)
{
    return NetTcpIsCurrent(tcp, slot, generation) && tcp->Records[slot].State != NET_TCP_STATE_CLOSED;
}

static bool __ProcessText(NetTcp_t*, uint32_t, uint64_t, const __Segment_t*);
static void __ProcessFin(NetTcp_t*, uint32_t, uint64_t, const __Segment_t*, bool);

static uint32_t
__ReceiveSynSent(
    _In_ NetTcp_t*    tcp,
    _In_ uint32_t     slot,
    _In_ uint64_t     now,
    _In_ __Segment_t* segment)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint64_t        generation = NetTcpGetGeneration(tcp, slot);
    uint32_t        acknowledgment = segment->Info.Acknowledgment;
    bool            hasAck = __HasFlag(segment, NET_TCP_FLAG_ACK);
    bool            textKept;

    // First, the ACK: it must cover the SYN and nothing beyond it,
    // ISS < SEG.ACK <= SND.NXT. A bad one gets <SEQ=SEG.ACK><CTL=RST>,
    // unless the segment is a reset.
    if (hasAck && (NetTcpSequenceIsBeforeOrAt(acknowledgment, record->InitialSendSequence) ||
                   NetTcpSequenceIsAfter(acknowledgment, record->SendNext))) {
        NetTcpReplyReset(tcp, now, segment->Ip, &segment->Info);
        return NET_TCP_DROP_ACKNOWLEDGMENT;
    }

    // Second, the RST. It only counts with an acceptable ACK (RFC 5961
    // section 3.2), and then the peer refused the connection.
    if (__HasFlag(segment, NET_TCP_FLAG_RST)) {
        if (!hasAck) {
            return NET_TCP_DROP_NO_ACK;
        }
        tcp->Stats.ResetsReceived++;
        NetTcpEndConnection(tcp, slot, OS_ECONNREFUSED, now);
        return __TAKEN;
    }

    // Fourth, the SYN. A segment with neither SYN nor RST is dropped.
    if (!__HasFlag(segment, NET_TCP_FLAG_SYN)) {
        return NET_TCP_DROP_NO_ACK;
    }
    record->InitialReceiveSequence = segment->Info.Sequence;
    record->ReceiveNext = NetTcpSequenceAdd(segment->Info.Sequence, 1);
    if (segment->Info.Mss != 0) {
        // Never more than this side announced (RFC 9293 section 3.7.1), and
        // never less than MinSendMss.
        record->SendMss = NetTcpSendMss(tcp, segment->Info.Mss, record->LocalMss);
    }

    if (!hasAck) {
        // Simultaneous open: SYN-RECEIVED, and a SYN-ACK with the same ISS.
        // The send window is taken when the handshake ends.
        NetTcpEnterState(tcp, slot, NET_TCP_STATE_SYN_RECEIVED, now);
        NetTcpSendSyn(tcp, slot, now);
        return __TAKEN;
    }

    // The SYN was acknowledged: ESTABLISHED, and an acknowledgment of the
    // SYN of the peer at the end of the pass.
    __TakeRoundTrip(tcp, record, now, segment);
    record->SendUnacknowledged = acknowledgment;
    NetTcpStopRetransmit(tcp, slot);
    __TakeSendWindow(record, segment);
    NetTcpEnterState(tcp, slot, NET_TCP_STATE_ESTABLISHED, now);
    NetTcpMarkPass(tcp, slot, NET_TCP_PASS_ACK_NOW);
    NetTcpRaiseEvent(tcp, slot, now, NET_TCP_EVENT_CONNECTED, OS_EOK);

    // Text and a FIN of the SYN-ACK follow the steps of ESTABLISHED.
    __StripSyn(segment);
    if (__IsLive(tcp, slot, generation)) {
        textKept = __ProcessText(tcp, slot, now, segment);
        if (__IsLive(tcp, slot, generation)) {
            __ProcessFin(tcp, slot, now, segment, textKept);
        }
    }
    return __TAKEN;
}

/**
 * RFC 9293 section 3.10.7.4: the synchronized states, and SYN-RECEIVED after
 * the SYN-ACK.
 */

// A SYN that repeats the first SYN of the peer in SYN-RECEIVED. The sequence
// check would refuse it, since it lies one before RCV.NXT, so it is handled
// first. In a simultaneous open the SYN-ACK of the peer ends the handshake,
// and its SYN is taken off. A connection of a listener sends its SYN-ACK
// again, without counting a retry, because the peer did not get it.
static uint32_t
__CheckRepeatedSyn(
    _In_    NetTcp_t*    tcp,
    _In_    uint32_t     slot,
    _In_    uint64_t     now,
    _InOut_ __Segment_t* segment)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (record->State != NET_TCP_STATE_SYN_RECEIVED || !__HasFlag(segment, NET_TCP_FLAG_SYN) ||
        __HasFlag(segment, NET_TCP_FLAG_RST) || segment->Info.Sequence != record->InitialReceiveSequence) {
        return __NEXT;
    }
    if (record->OpenKind == NET_TCP_OPEN_ACTIVE && __HasFlag(segment, NET_TCP_FLAG_ACK)) {
        __StripSyn(segment);
        return __NEXT;
    }
    NetTcpSendSyn(tcp, slot, now);
    return __TAKEN;
}

// Tells if a segment is acceptable: the table of RFC 9293 section 3.10.7.4.
// A segment of length zero must start in the window, or at RCV.NXT when the
// window is zero. A longer one must have its first or last sequence number
// in a window that is not zero.
static bool
__IsAcceptable(
    _In_ const NetTcpRecord_t* record,
    _In_ const __Segment_t*    segment)
{
    uint32_t next = record->ReceiveNext;
    uint32_t window = record->ReceiveWindow;
    uint32_t first = segment->Info.Sequence;
    uint32_t last;

    if (segment->Length == 0) {
        if (window == 0) {
            return first == next;
        }
        return NetTcpSequenceIsInside(first, next, window);
    }
    // A window of zero holds no sequence number, so text is never
    // acceptable then.
    last = NetTcpSequenceAdd(first, segment->Length - 1);
    return NetTcpSequenceIsInside(first, next, window) || NetTcpSequenceIsInside(last, next, window);
}

// First, the sequence number. An unacceptable segment gets an acknowledgment
// and is dropped, unless it is a reset. A SYN gets a challenge acknowledgment
// whatever its sequence number (RFC 5961 section 4.2). The FIN of the peer
// sent again in TIME-WAIT is acknowledged and restarts TIME-WAIT.
static uint32_t
__CheckSequence(
    _In_ NetTcp_t*          tcp,
    _In_ uint32_t           slot,
    _In_ uint64_t           now,
    _In_ const __Segment_t* segment)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (__IsAcceptable(record, segment)) {
        return __NEXT;
    }
    if (__HasFlag(segment, NET_TCP_FLAG_RST)) {
        return NET_TCP_DROP_SEQUENCE;
    }
    if (__HasFlag(segment, NET_TCP_FLAG_SYN)) {
        NetTcpMarkChallengeAck(tcp, slot, now);
        return NET_TCP_DROP_CHALLENGED;
    }
    if (record->State == NET_TCP_STATE_TIME_WAIT && __HasFlag(segment, NET_TCP_FLAG_FIN) &&
        NetTcpSequenceAdd(segment->Info.Sequence, segment->Length) == record->ReceiveNext) {
        NetTcpSetLifeDeadline(tcp, slot, tcp->Config.TimeWaitNanoseconds, now);
        NetTcpMarkPass(tcp, slot, NET_TCP_PASS_ACK_NOW);
        return __TAKEN;
    }
    NetTcpMarkPass(tcp, slot, NET_TCP_PASS_ACK_NOW);
    return NET_TCP_DROP_SEQUENCE;
}

// Second, the RST. It is obeyed only at exactly RCV.NXT. Elsewhere in the
// window it gets a challenge acknowledgment (RFC 5961 section 3.2).
static uint32_t
__CheckReset(
    _In_ NetTcp_t*          tcp,
    _In_ uint32_t           slot,
    _In_ uint64_t           now,
    _In_ const __Segment_t* segment)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (!__HasFlag(segment, NET_TCP_FLAG_RST)) {
        return __NEXT;
    }
    if (segment->Info.Sequence != record->ReceiveNext) {
        NetTcpMarkChallengeAck(tcp, slot, now);
        return NET_TCP_DROP_CHALLENGED;
    }

    tcp->Stats.ResetsReceived++;
    switch (record->State) {
        case NET_TCP_STATE_SYN_RECEIVED:
            // An active open was refused. A connection of a listener was
            // reset before its handshake ended.
            NetTcpEndConnection(tcp, slot, record->OpenKind == NET_TCP_OPEN_ACTIVE ? OS_ECONNREFUSED : OS_ECONNRESET,
                                now);
            break;
        case NET_TCP_STATE_TIME_WAIT:
            // RFC 9293 closes the record, which RFC 1337 discusses. Linux does
            // the same by default.
            NetTcpFinishConnection(tcp, slot, now);
            break;
        default:
            NetTcpEndConnection(tcp, slot, OS_ECONNRESET, now);
            break;
    }
    return __TAKEN;
}

// Fourth, the SYN. A SYN on a synchronized connection gets a challenge
// acknowledgment and is dropped (RFC 5961 section 4.2), also in SYN-RECEIVED
// of a listener's connection and in TIME-WAIT.
static uint32_t
__CheckSyn(
    _In_ NetTcp_t*          tcp,
    _In_ uint32_t           slot,
    _In_ uint64_t           now,
    _In_ const __Segment_t* segment)
{
    if (!__HasFlag(segment, NET_TCP_FLAG_SYN)) {
        return __NEXT;
    }
    NetTcpMarkChallengeAck(tcp, slot, now);
    return NET_TCP_DROP_CHALLENGED;
}

// Tells if the FIN of a record was acknowledged.
static bool
__FinIsAcknowledged(
    _In_ const NetTcpRecord_t* record)
{
    return record->SendEnd == NET_TCP_SEND_END_FIN_SENT &&
           record->SendUnacknowledged == NetTcpSequenceAdd(record->FinSequence, 1);
}

// The ACK of SYN-RECEIVED: SND.UNA < SEG.ACK <= SND.NXT ends the handshake,
// with the send window of this segment. Anything else gets
// <SEQ=SEG.ACK><CTL=RST>. Sets handshakeOut when the handshake ended.
static uint32_t
__CheckHandshakeAck(
    _In_  NetTcp_t*          tcp,
    _In_  uint32_t           slot,
    _In_  uint64_t           now,
    _In_  const __Segment_t* segment,
    _Out_ bool*              handshakeOut)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint32_t        acknowledgment = segment->Info.Acknowledgment;

    *handshakeOut = false;
    if (record->State != NET_TCP_STATE_SYN_RECEIVED) {
        return __NEXT;
    }
    if (!NetTcpSequenceIsAfter(acknowledgment, record->SendUnacknowledged) ||
        NetTcpSequenceIsAfter(acknowledgment, record->SendNext)) {
        NetTcpReplyReset(tcp, now, segment->Ip, &segment->Info);
        return NET_TCP_DROP_ACKNOWLEDGMENT;
    }
    __TakeSendWindow(record, segment);
    NetTcpEnterState(tcp, slot, NET_TCP_STATE_ESTABLISHED, now);
    *handshakeOut = true;
    return __NEXT;
}

// Takes an acknowledgment of new sequence numbers: the acknowledged bytes go
// back to the send buffer with one SendConsume, SND.UNA moves, the range
// that waits to be sent again starts at it at the earliest, and the
// congestion window follows (congestion.c). The SYN and the FIN take a
// sequence number but no byte of the buffer, and the SYN does not count for
// the congestion window either. Sets restartOut when the retransmission
// deadline may start again (RFC 6582 section 3.2, step 5). Returns OS_EOK or
// the error of SendConsume.
static oserr_t
__TakeAcknowledged(
    _In_  NetTcp_t* tcp,
    _In_  uint32_t  slot,
    _In_  uint32_t  acknowledgment,
    _Out_ bool*     restartOut)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint32_t        acknowledged = NetTcpSequenceDistance(record->SendUnacknowledged, acknowledgment);
    uint32_t        bytes;
    oserr_t         oserr;

    if (record->SendUnacknowledged == record->InitialSendSequence) {
        acknowledged--;
    }
    bytes = acknowledged;
    if (record->SendEnd == NET_TCP_SEND_END_FIN_SENT &&
        NetTcpSequenceIsInside(record->FinSequence, record->SendUnacknowledged,
                               NetTcpSequenceDistance(record->SendUnacknowledged, acknowledgment))) {
        bytes--;
    }
    if (bytes != 0 && NetTcpHasBuffers(record)) {
        oserr = record->Handlers.SendConsume(record->Handlers.Context, bytes);
        if (oserr != OS_EOK) {
            WARNING("NET-TCP: the send buffer of a socket is broken: %u", oserr);
            return oserr;
        }
    }

    // An empty range follows SND.UNA, so its ends stay comparable with the
    // sequence numbers in flight. A range that waits loses what the peer has
    // now. It never reaches past SND.NXT, which an acknowledgment does not
    // pass either.
    record->SendUnacknowledged = acknowledgment;
    if (record->ResendNext == record->ResendEnd) {
        record->ResendNext = acknowledgment;
        record->ResendEnd = acknowledgment;
    } else if (NetTcpSequenceIsAfter(acknowledgment, record->ResendNext)) {
        record->ResendNext = acknowledgment;
    }
    *restartOut = true;
    if (acknowledged != 0) {
        *restartOut = NetTcpCongestionAcknowledged(tcp, record, acknowledged);
    }
    return OS_EOK;
}

// The test of a duplicate acknowledgment of RFC 5681 section 2: sequence
// numbers are in flight, the segment carries no text, no SYN and no FIN, it
// acknowledges SND.UNA, and it advertises the window of the last one. Linux
// tests nearly the same (FLAG_NOT_DUP in tcp_ack). An answer to a window
// probe repeats a window of zero and tells of no loss, so such an
// acknowledgment is never a duplicate here.
static bool
__IsDuplicateAck(
    _In_ const NetTcpRecord_t* record,
    _In_ const __Segment_t*    segment)
{
    return record->SendUnacknowledged != record->SendNext && segment->Info.TextLength == 0 &&
           (segment->Info.Flags & (NET_TCP_FLAG_SYN | NET_TCP_FLAG_FIN)) == 0 &&
           segment->Info.Acknowledgment == record->SendUnacknowledged && segment->Info.Window == record->SendWindow &&
           segment->Info.Window != 0;
}

// The ACK of the synchronized states. An ACK beyond SND.NXT, or further back
// than the largest window of the peer, gets a challenge acknowledgment and is
// dropped (RFC 5961 section 5.2). A new one moves SND.UNA, and the
// retransmission deadline starts again for what is left (RFC 6298 section
// 5). Then the send window is taken, where a window of zero that opens sends
// everything in flight again. Then the steps of each state.
static uint32_t
__ProcessAck(
    _In_ NetTcp_t*          tcp,
    _In_ uint32_t           slot,
    _In_ uint64_t           now,
    _In_ const __Segment_t* segment)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint32_t        acknowledgment = segment->Info.Acknowledgment;
    uint32_t        oldest = record->SendUnacknowledged - record->MaxSendWindow;
    bool            restart;
    bool            larger;
    bool            opened;
    oserr_t         oserr;

    if (NetTcpSequenceIsAfter(acknowledgment, record->SendNext) ||
        NetTcpSequenceIsBefore(acknowledgment, oldest)) {
        NetTcpMarkChallengeAck(tcp, slot, now);
        return NET_TCP_DROP_ACKNOWLEDGMENT;
    }

    // Any acceptable acknowledgment shows that the peer is alive, which a
    // window of zero needs (__OnProbe in timer.c).
    record->PeerSilentSince = now;
    if (NetTcpSequenceIsAfter(acknowledgment, record->SendUnacknowledged)) {
        __TakeRoundTrip(tcp, record, now, segment);
        oserr = __TakeAcknowledged(tcp, slot, acknowledgment, &restart);
        if (oserr != OS_EOK) {
            NetTcpAbortConnection(tcp, slot, oserr, now);
            return __TAKEN;
        }
        // RFC 6298 section 5.3, but only for the first partial
        // acknowledgment of a fast recovery (RFC 6582 section 3.2, step 5).
        if (restart) {
            NetTcpStopRetransmit(tcp, slot);
            if (record->SendUnacknowledged != record->SendNext) {
                NetTcpStartRetransmit(tcp, slot, now);
            }
        }
        // Room in the windows and in the send buffer: the end of the pass
        // sends what may follow.
        NetTcpMarkPass(tcp, slot, NET_TCP_PASS_SEND);
    } else if (__IsDuplicateAck(record, segment)) {
        // A fast retransmit, or a larger window in fast recovery, may let a
        // segment leave.
        NetTcpCongestionDuplicate(tcp, record);
        NetTcpMarkPass(tcp, slot, NET_TCP_PASS_SEND);
    }

    // The send window is taken from the newest segment only: SND.WL1 <
    // SEG.SEQ, or SND.WL1 = SEG.SEQ and SND.WL2 =< SEG.ACK. An old
    // acknowledgment changes nothing. A larger window lets more leave.
    if (NetTcpSequenceIsAtOrAfter(acknowledgment, record->SendUnacknowledged) &&
        (NetTcpSequenceIsBefore(record->SendWindowSequence, segment->Info.Sequence) ||
         (record->SendWindowSequence == segment->Info.Sequence &&
          NetTcpSequenceIsBeforeOrAt(record->SendWindowAcknowledgment, acknowledgment)))) {
        larger = segment->Info.Window > record->SendWindow;
        opened = larger && record->SendWindow == 0;
        __TakeSendWindow(record, segment);
        // The peer had no room for what is in flight: the byte or the FIN of
        // a probe, or segments that the window closed on. All of it is sent
        // again at once from SND.UNA, inside the windows. That is no loss, so
        // the congestion window stays.
        if (opened) {
            record->ResendNext = record->SendUnacknowledged;
            record->ResendEnd = record->SendNext;
        }
        // A window that opened ends the persist timer. If it is still too
        // small, the output starts the timer again with a fresh count.
        if (larger) {
            NetTcpEndPersist(tcp, slot, now);
            NetTcpMarkPass(tcp, slot, NET_TCP_PASS_SEND);
        }
    }

    switch (record->State) {
        case NET_TCP_STATE_FIN_WAIT_1:
            if (__FinIsAcknowledged(record)) {
                NetTcpEnterState(tcp, slot, NET_TCP_STATE_FIN_WAIT_2, now);
                NetTcpReleaseSocket(tcp, slot, now);
            }
            return __NEXT;
        case NET_TCP_STATE_CLOSING:
            // Otherwise the segment is ignored.
            if (__FinIsAcknowledged(record)) {
                NetTcpEnterState(tcp, slot, NET_TCP_STATE_TIME_WAIT, now);
                NetTcpReleaseSocket(tcp, slot, now);
            }
            return __TAKEN;
        case NET_TCP_STATE_LAST_ACK:
            // The only thing that can arrive is the acknowledgment of the FIN.
            if (__FinIsAcknowledged(record)) {
                NetTcpFinishConnection(tcp, slot, now);
            }
            return __TAKEN;
        default:
            return __NEXT;
    }
}

// Ends the handshake of SYN-RECEIVED for the layer: a FIN that shutdown or
// close asked for meanwhile is due now, and an OPEN socket hears of the
// connection.
static void
__FinishHandshake(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (record->SendEnd == NET_TCP_SEND_END_FIN_DUE) {
        // ESTABLISHED marked the record to send, so the FIN leaves at the end
        // of the pass, after the bytes of the send buffer.
        NetTcpEnterState(tcp, slot, NET_TCP_STATE_FIN_WAIT_1, now);
    }
    NetTcpRaiseEvent(tcp, slot, now,
                     record->OpenKind == NET_TCP_OPEN_PASSIVE ? NET_TCP_EVENT_ACCEPTABLE : NET_TCP_EVENT_CONNECTED,
                     OS_EOK);
}

// Tells if a state takes text (RFC 9293 section 3.10.7.4, sixth step).
static bool
__TakesText(
    _In_ enum NetTcpState state)
{
    return state == NET_TCP_STATE_ESTABLISHED || state == NET_TCP_STATE_FIN_WAIT_1 ||
           state == NET_TCP_STATE_FIN_WAIT_2;
}

// Copies length bytes of the text of a segment, starting at the sequence
// number first, into the receive buffer at its place after RCV.NXT. Returns
// OS_EOK, the error of ReceiveSpans, or a logged packet-layer error.
static oserr_t
__CopyText(
    _In_ NetTcp_t*          tcp,
    _In_ NetTcpRecord_t*    record,
    _In_ const __Segment_t* segment,
    _In_ uint32_t           first,
    _In_ uint32_t           length)
{
    NetTcpSpan_t spans[NET_TCP_MAX_SPANS];
    uint32_t     spanCount;
    uint32_t     total = 0;
    uint32_t     offset;
    uint32_t     i;
    oserr_t      oserr;

    oserr = record->Handlers.ReceiveSpans(record->Handlers.Context,
                                          NetTcpSequenceDistance(record->ReceiveNext, first), length, spans,
                                          &spanCount);
    if (oserr != OS_EOK) {
        WARNING("NET-TCP: the receive buffer of a socket is broken: %u", oserr);
        return oserr;
    }
    if (spanCount > NET_TCP_MAX_SPANS) {
        WARNING("NET-TCP: the receive buffer of a socket gave %u spans", spanCount);
        return OS_EPROTOCOL;
    }
    for (i = 0; i < spanCount; i++) {
        total += spans[i].Length;
    }
    if (total != length) {
        WARNING("NET-TCP: the receive buffer of a socket gave %u bytes for %u", total, length);
        return OS_EPROTOCOL;
    }

    // The spans hold exactly length bytes, in order. Each takes its part of
    // the text straight from the packet.
    offset = segment->TextOffset + NetTcpSequenceDistance(segment->Info.Sequence, first);
    for (i = 0; i < spanCount; i++) {
        if (spans[i].Length == 0) {
            continue;
        }
        oserr = NetPacketCopyTo(tcp->Services.Packets, segment->Packet, offset, spans[i].Length, spans[i].Data,
                                spans[i].Length);
        if (oserr != OS_EOK) {
            ERROR("NET-TCP: copying the text of a segment failed: %u", oserr);
            return oserr;
        }
        offset += spans[i].Length;
    }
    tcp->Stats.BytesReceived += length;
    return OS_EOK;
}

// Takes the FIN of the peer at RCV.NXT (RFC 9293 section 3.10.7.4, eighth
// step): the state moves on, RCV.NXT moves past the FIN and the FIN is
// acknowledged at once.
static void
__TakeFin(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    switch (record->State) {
        case NET_TCP_STATE_ESTABLISHED:
            NetTcpEnterState(tcp, slot, NET_TCP_STATE_CLOSE_WAIT, now);
            break;
        case NET_TCP_STATE_FIN_WAIT_1:
            // The ACK step moved a record whose FIN was acknowledged to
            // FIN-WAIT-2, so this is a simultaneous close.
            NetTcpEnterState(tcp, slot, NET_TCP_STATE_CLOSING, now);
            break;
        case NET_TCP_STATE_FIN_WAIT_2:
            NetTcpEnterState(tcp, slot, NET_TCP_STATE_TIME_WAIT, now);
            break;
        default:
            // CLOSE-WAIT, CLOSING, LAST-ACK and TIME-WAIT have the FIN of the
            // peer already, which is then before RCV.NXT.
            return;
    }
    record->PeerFin = NET_TCP_PEER_FIN_NONE;
    record->ReceiveNext = NetTcpSequenceAdd(record->ReceiveNext, 1);
    NetTcpMarkPass(tcp, slot, NET_TCP_PASS_ACK_NOW);
    NetTcpRaiseEvent(tcp, slot, now, NET_TCP_EVENT_PEER_CLOSED, OS_EOK);
}

// Text at RCV.NXT: copies it, joins the held ranges that follow it, makes
// all of it readable and moves RCV.NXT. The acknowledgment goes at once when
// a gap closed or more than a full segment is not acknowledged, and is
// delayed otherwise. A FIN held at the new RCV.NXT is taken. Returns OS_EOK
// or the error of a function of the buffer.
static oserr_t
__TakeInOrder(
    _In_ NetTcp_t*          tcp,
    _In_ uint32_t           slot,
    _In_ uint64_t           now,
    _In_ const __Segment_t* segment,
    _In_ uint32_t           end)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint32_t        heldBefore = record->HeldCount;
    uint32_t        readable;
    uint32_t        length;
    oserr_t         oserr;

    oserr = __CopyText(tcp, record, segment, record->ReceiveNext, NetTcpSequenceDistance(record->ReceiveNext, end));
    if (oserr != OS_EOK) {
        return oserr;
    }
    readable = NetTcpHeldJoin(record, end);
    length = NetTcpSequenceDistance(record->ReceiveNext, readable);
    oserr = record->Handlers.ReceiveCommit(record->Handlers.Context, length);
    if (oserr != OS_EOK) {
        WARNING("NET-TCP: the receive buffer of a socket is broken: %u", oserr);
        return oserr;
    }

    // The bytes now take room of the buffer, so the window shrinks by them
    // and its right edge stays where it was.
    record->ReceiveNext = readable;
    record->ReceiveWindow = length < record->ReceiveWindow ? record->ReceiveWindow - length : 0;

    // RFC 5681 section 4.2 and design section 3: at once after a segment
    // that closes a gap, and when more than one full segment waits for its
    // acknowledgment (as Linux __tcp_ack_snd_check).
    if (record->HeldCount < heldBefore ||
        NetTcpSequenceDistance(record->AcknowledgedNext, record->ReceiveNext) > record->ReceiveMss) {
        NetTcpMarkPass(tcp, slot, NET_TCP_PASS_ACK_NOW);
    } else {
        NetTcpMarkPass(tcp, slot, NET_TCP_PASS_ACK_DELAYED);
    }
    if (record->PeerFin == NET_TCP_PEER_FIN_HELD && record->PeerFinSequence == record->ReceiveNext) {
        __TakeFin(tcp, slot, now);
    }
    return OS_EOK;
}

// Text ahead of RCV.NXT: kept in the held list and copied to its place, if
// the list has room for it. It is acknowledged at once, so the peer sees a
// duplicate acknowledgment (RFC 5681 section 4.2). Sets keptOut when the
// whole range is held now. Returns OS_EOK or the error of ReceiveSpans.
static oserr_t
__HoldOutOfOrder(
    _In_  NetTcp_t*          tcp,
    _In_  uint32_t           slot,
    _In_  const __Segment_t* segment,
    _In_  uint32_t           first,
    _In_  uint32_t           end,
    _Out_ bool*              keptOut)
{
    NetTcpRecord_t*       record = &tcp->Records[slot];
    enum NetTcpHeldResult result;
    uint32_t              length = NetTcpSequenceDistance(first, end);
    oserr_t               oserr;

    NetTcpMarkPass(tcp, slot, NET_TCP_PASS_ACK_NOW);
    result = NetTcpHeldInsert(record, first, end);
    *keptOut = result != NET_TCP_HELD_FULL;
    switch (result) {
        case NET_TCP_HELD_COVERED:
            return OS_EOK;
        case NET_TCP_HELD_FULL:
            tcp->Stats.OutOfOrderDropped++;
            return OS_EOK;
        case NET_TCP_HELD_REPLACED:
            tcp->Stats.OutOfOrderDropped++;
            break;
        default:
            break;
    }
    tcp->Stats.OutOfOrderHeld++;
    oserr = __CopyText(tcp, record, segment, first, length);
    if (oserr != OS_EOK) {
        return oserr;
    }
    tcp->Stats.BytesReceivedOutOfOrder += length;
    return OS_EOK;
}

// Sixth, the text (RFC 9293 section 3.10.7.4). The part before RCV.NXT and
// the part past the right edge of the window are cut off. What is left is
// taken in order or held. In the states that take no text it is ignored.
// Text that the layer can no longer read, because it closed the socket,
// resets the connection (RFC 1122 section 4.2.2.13). A broken buffer resets
// it too, so the caller checks the record afterwards. Returns false when
// text out of order was not kept, so a FIN behind it must not be held. A FIN
// behind text that was cut at the right edge lies past the window, which
// the FIN step checks itself.
static bool
__ProcessText(
    _In_ NetTcp_t*          tcp,
    _In_ uint32_t           slot,
    _In_ uint64_t           now,
    _In_ const __Segment_t* segment)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint32_t        first = segment->Info.Sequence;
    uint32_t        end = NetTcpSequenceAdd(first, segment->Info.TextLength);
    uint32_t        edge = NetTcpSequenceAdd(record->ReceiveNext, record->ReceiveWindow);
    bool            kept = true;
    bool            held;
    oserr_t         oserr;

    if (segment->Info.TextLength == 0) {
        return true;
    }
    if (!__TakesText(record->State)) {
        tcp->Stats.TextNotTaken++;
        return true;
    }

    // The sequence check let the segment through, so its first or its last
    // byte lies in the window, and what is left after the cuts is never
    // empty. Bytes before RCV.NXT came twice, bytes past the edge do not fit.
    if (NetTcpSequenceIsBefore(first, record->ReceiveNext)) {
        tcp->Stats.BytesTrimmed += NetTcpSequenceDistance(first, record->ReceiveNext);
        first = record->ReceiveNext;
    }
    if (NetTcpSequenceIsAfter(end, edge)) {
        tcp->Stats.BytesTrimmed += NetTcpSequenceDistance(edge, end);
        end = edge;
    }
    if (record->SocketState != NET_TCP_SOCKET_OPEN) {
        tcp->Stats.TextAfterClose++;
        NetTcpAbortConnection(tcp, slot, OS_ECONNABORTED, now);
        return false;
    }

    // A larger segment than any before raises the size of a full segment,
    // never above what this side announced.
    if (segment->Info.TextLength > record->ReceiveMss) {
        record->ReceiveMss = segment->Info.TextLength < record->LocalMss ? segment->Info.TextLength : record->LocalMss;
    }

    if (first == record->ReceiveNext) {
        oserr = __TakeInOrder(tcp, slot, now, segment, end);
    } else {
        oserr = __HoldOutOfOrder(tcp, slot, segment, first, end, &held);
        kept = held;
    }
    if (oserr != OS_EOK) {
        NetTcpAbortConnection(tcp, slot, oserr, now);
        return false;
    }
    return kept;
}

// Eighth, the FIN. It is taken at exactly RCV.NXT, after the text of the
// segment, and acknowledged at once. A FIN ahead of RCV.NXT is held when the
// text before it in this segment was kept and the FIN lies inside the window,
// and taken once RCV.NXT reaches it. A FIN before RCV.NXT never gets here,
// since the sequence check drops a segment that lies wholly before RCV.NXT.
static void
__ProcessFin(
    _In_ NetTcp_t*          tcp,
    _In_ uint32_t           slot,
    _In_ uint64_t           now,
    _In_ const __Segment_t* segment,
    _In_ bool               textKept)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint32_t        position;
    uint32_t        edge;

    if (!__HasFlag(segment, NET_TCP_FLAG_FIN)) {
        return;
    }
    position = NetTcpSequenceAdd(segment->Info.Sequence, segment->Info.TextLength);
    if (position == record->ReceiveNext) {
        __TakeFin(tcp, slot, now);
        return;
    }

    edge = NetTcpSequenceAdd(record->ReceiveNext, record->ReceiveWindow);
    if (!textKept || !__TakesText(record->State) || !NetTcpSequenceIsBefore(position, edge)) {
        return;
    }
    record->PeerFin = NET_TCP_PEER_FIN_HELD;
    record->PeerFinSequence = position;
    NetTcpMarkPass(tcp, slot, NET_TCP_PASS_ACK_NOW);
}

static uint32_t
__ReceiveSynchronized(
    _In_ NetTcp_t*    tcp,
    _In_ uint32_t     slot,
    _In_ uint64_t     now,
    _In_ __Segment_t* segment)
{
    uint64_t generation = NetTcpGetGeneration(tcp, slot);
    bool     handshake;
    bool     textKept;
    uint32_t result;

    result = __CheckRepeatedSyn(tcp, slot, now, segment);
    if (result != __NEXT) {
        return result;
    }
    result = __CheckSequence(tcp, slot, now, segment);
    if (result != __NEXT) {
        return result;
    }
    result = __CheckReset(tcp, slot, now, segment);
    if (result != __NEXT) {
        return result;
    }
    // Third, security and precedence, which this stack does not use.
    result = __CheckSyn(tcp, slot, now, segment);
    if (result != __NEXT) {
        return result;
    }

    // Fifth, the ACK. A segment without it is dropped.
    if (!__HasFlag(segment, NET_TCP_FLAG_ACK)) {
        return NET_TCP_DROP_NO_ACK;
    }
    result = __CheckHandshakeAck(tcp, slot, now, segment, &handshake);
    if (result != __NEXT) {
        return result;
    }
    result = __ProcessAck(tcp, slot, now, segment);
    if (handshake && NetTcpIsCurrent(tcp, slot, generation)) {
        __FinishHandshake(tcp, slot, now);
    }
    if (result != __NEXT || !NetTcpIsCurrent(tcp, slot, generation)) {
        return result == __NEXT ? __TAKEN : result;
    }

    // Sixth, the URG bit, which is ignored (RFC 6093). Then the text, which
    // may end the connection, and the FIN.
    textKept = __ProcessText(tcp, slot, now, segment);
    if (__IsLive(tcp, slot, generation)) {
        __ProcessFin(tcp, slot, now, segment, textKept);
    }
    return __TAKEN;
}

/**
 * The handler of IPv4.
 */

// Hands a checked segment to its record, by the state of the record.
static uint32_t
__Dispatch(
    _In_ NetTcp_t*    tcp,
    _In_ uint64_t     now,
    _In_ __Segment_t* segment)
{
    NetTcpRecord_t* record;
    NetPortEntry_t  entry;
    uint32_t        slot;
    oserr_t         oserr;

    oserr = NetPortTableLookup(tcp->Ports, &segment->Tuple, &entry);
    if (oserr == OS_ENOENT) {
        return __ReceiveNoRecord(tcp, now, segment);
    }
    if (oserr != OS_EOK) {
        ERROR("NET-TCP: looking up the record of a segment failed: %u", oserr);
        return NET_TCP_DROP_INTERNAL;
    }

    // A record removes its entry when its connection ends, so every entry
    // names a record that is in use.
    slot = (uint32_t)entry.SocketKey;
    record = &tcp->Records[slot];
    // A socket that is only bound has an entry but no connection. It is
    // treated as no record (RFC 9293 section 3.10.7.1).
    if (record->State == NET_TCP_STATE_CLOSED) {
        return __ReceiveNoRecord(tcp, now, segment);
    }
    if (record->State == NET_TCP_STATE_LISTEN) {
        return __ReceiveListen(tcp, slot, now, segment);
    }
    if (record->SocketState == NET_TCP_SOCKET_WAITING || record->SocketState == NET_TCP_SOCKET_OFFERED) {
        return __ReceiveWaiting(tcp, slot, segment);
    }
    if (record->State == NET_TCP_STATE_SYN_SENT) {
        return __ReceiveSynSent(tcp, slot, now, segment);
    }
    return __ReceiveSynchronized(tcp, slot, now, segment);
}

// Reads and checks a segment before it reaches a record: a broadcast
// destination, the length of the header and the checksum.
static uint32_t
__CheckSegment(
    _In_  NetTcp_t*              tcp,
    _In_  const NetPacketRef_t*  packet,
    _In_  const NetIpv4Header_t* header,
    _Out_ __Segment_t*           segmentOut)
{
    uint32_t result;
    oserr_t  oserr;

    // TCP talks to one host. IPv4 hands over broadcasts too (Delivery).
    if (header->Delivery != NET_IPV4_DELIVERY_UNICAST) {
        return NET_TCP_DROP_BROADCAST;
    }
    result = __ReadSegment(tcp, packet, header, segmentOut);
    if (result != __TAKEN) {
        return result;
    }
    oserr = __CheckChecksum(tcp, packet, header);
    if (oserr != OS_EOK) {
        return oserr == OS_EPROTOCOL ? NET_TCP_DROP_CHECKSUM : NET_TCP_DROP_INTERNAL;
    }
    return __TAKEN;
}

void
NetTcpReceive(
    _In_    void*                  context,
    _In_    uint64_t               now,
    _In_    NetPacketContext_t*    packets,
    _InOut_ NetPacketRef_t*        packet,
    _In_    const NetIpv4Header_t* header)
{
    NetTcp_t*   tcp = context;
    __Segment_t segment;
    uint32_t    result;

    tcp->Stats.Received++;
    result = __CheckSegment(tcp, packet, header, &segment);
    if (result == __TAKEN) {
        // After quiesce no record takes a segment, and nothing is answered.
        result = tcp->State == NET_TCP_MODULE_RUNNING ? __Dispatch(tcp, now, &segment) : NET_TCP_DROP_NO_SOCKET;
    }

    // The text step copied the text out of the packet, and nothing of the
    // segment is kept, so the receive buffer goes back to the adapter now.
    NetTcpReleasePacket(tcp, packet, "a received segment");

    if (result == __TAKEN || result == __NEXT) {
        tcp->Stats.Accepted++;
    } else {
        tcp->Stats.Dropped[result]++;
    }
}
