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
 * The congestion window of a connection: Reno (RFC 5681) with NewReno
 * (RFC 6582).
 *
 * A connection may have at most the smaller of the window of the peer and
 * its congestion window in flight. The congestion window starts at the
 * first window of RFC 6928 and grows with every acknowledgment of new data:
 * by up to one segment per acknowledgment while it is below the slow start
 * threshold (slow start), and by one segment per window of acknowledged
 * bytes above it (congestion avoidance). When the retransmission deadline
 * fires, the threshold falls to half of what was in flight and the window to
 * one segment, and slow start begins again.
 *
 * Three duplicate acknowledgments in a row mean that a segment was lost and
 * later ones arrived. The segment is sent again at once (fast retransmit),
 * and the window is set to half of what was in flight plus the three
 * segments that left the network. Each further duplicate adds one segment,
 * so new segments keep the flight going (fast recovery). NewReno keeps the
 * recovery until everything that was in flight when it started is
 * acknowledged: an acknowledgment short of that point (partial) sends the
 * next missing segment at once.
 *
 * The window counts bytes. Linux counts segments instead (tcp_slow_start,
 * tcp_cong_avoid_ai, from memory), which comes to the same for full
 * segments.
 */

#include "tcp-private.h"

// The first congestion window of RFC 6928 section 2:
// min(InitialWindowSegments * MSS, max(2 * MSS, 14600)).
static uint32_t
__InitialWindow(
    _In_ NetTcp_t*             tcp,
    _In_ const NetTcpRecord_t* record)
{
    uint32_t segments = tcp->Config.InitialWindowSegments * record->SendMss;
    uint32_t limit = 2U * record->SendMss;

    if (limit < NET_TCP_INITIAL_WINDOW_LIMIT) {
        limit = NET_TCP_INITIAL_WINDOW_LIMIT;
    }
    return segments < limit ? segments : limit;
}

void
NetTcpCongestionStart(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record)
{
    // RFC 6928 asks for one segment after a lost SYN or SYN-ACK. Linux only
    // does so when it was sent again more than once, since the first
    // retransmission time of 1 second makes one repeat common
    // (tcp_init_transfer).
    record->CongestionWindow = record->HandshakeRetries > 1 ? record->SendMss : __InitialWindow(tcp, record);
    record->SlowStartThreshold = NET_TCP_INITIAL_SLOW_START_THRESHOLD;
    record->AvoidanceBytes = 0;
    record->Recovery = NET_TCP_RECOVERY_NONE;
    record->DuplicateAcks = 0;
    // RFC 6582 section 3.2, step 1 names ISS. Its test keeps the segments of
    // an earlier recovery from starting a second one, and there is no earlier
    // one yet. So recover starts one lower, which lets the first data segment
    // have a fast retransmit too.
    record->RecoveryPoint = NetTcpSequenceAdd(record->InitialSendSequence, (uint32_t)-1);
}

// Grows the window outside fast recovery (RFC 5681 section 3.1).
static void
__GrowWindow(
    _In_ NetTcpRecord_t* record,
    _In_ uint32_t        acknowledged)
{
    // Slow start (equation 2): cwnd += min(N, SMSS).
    if (record->CongestionWindow < record->SlowStartThreshold) {
        record->CongestionWindow += acknowledged < record->SendMss ? acknowledged : record->SendMss;
        return;
    }
    // Congestion avoidance by counting bytes, which section 3.1 offers next
    // to equation 3: one SMSS for each window of acknowledged bytes.
    record->AvoidanceBytes += acknowledged;
    if (record->AvoidanceBytes >= record->CongestionWindow) {
        record->AvoidanceBytes -= record->CongestionWindow;
        record->CongestionWindow += record->SendMss;
    }
}

// Half of the flight (SND.UNA to SND.NXT), at least two segments: the slow
// start threshold of RFC 5681 equation 4.
static uint32_t
__HalfFlight(
    _In_ const NetTcpRecord_t* record)
{
    uint32_t threshold = NetTcpSequenceDistance(record->SendUnacknowledged, record->SendNext) / 2;

    return threshold < 2U * record->SendMss ? 2U * record->SendMss : threshold;
}

// Sets one segment at SND.UNA to be sent again before anything new: the fast
// retransmit, and the next missing segment after a partial acknowledgment.
// The segment goes inside the inflated window, so it needs no exception to
// the congestion window.
static void
__ResendFirst(
    _In_ NetTcpRecord_t* record)
{
    uint32_t flight = NetTcpSequenceDistance(record->SendUnacknowledged, record->SendNext);

    record->ResendNext = record->SendUnacknowledged;
    record->ResendEnd = NetTcpSequenceAdd(record->SendUnacknowledged,
                                          flight < record->SendMss ? flight : record->SendMss);
}

bool
NetTcpCongestionAcknowledged(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record,
    _In_ uint32_t        acknowledged)
{
    uint32_t flight = NetTcpSequenceDistance(record->SendUnacknowledged, record->SendNext);
    uint32_t window;
    bool     restart = true;

    record->DuplicateAcks = 0;
    switch (record->Recovery) {
        case NET_TCP_RECOVERY_FAST:
            if (NetTcpSequenceIsAfter(record->SendUnacknowledged, record->RecoveryPoint)) {
                // A full acknowledgment (RFC 6582 section 3.2, step 3, option
                // 1): min(ssthresh, max(FlightSize, SMSS) + SMSS), which
                // sends no burst of what the inflated window let wait.
                window = (flight > record->SendMss ? flight : record->SendMss) + record->SendMss;
                record->CongestionWindow = window < record->SlowStartThreshold ? window : record->SlowStartThreshold;
                record->Recovery = NET_TCP_RECOVERY_NONE;
                break;
            }
            // A partial acknowledgment (step 5): the next missing segment is
            // sent again at once, the window shrinks by what was
            // acknowledged and keeps one segment for the one sent again.
            __ResendFirst(record);
            tcp->Stats.PartialAckRetransmits++;
            record->CongestionWindow -= acknowledged < record->CongestionWindow ? acknowledged
                                                                               : record->CongestionWindow;
            if (acknowledged >= record->SendMss) {
                record->CongestionWindow += record->SendMss;
            }
            record->PartialAcks++;
            restart = record->PartialAcks == 1;
            break;
        case NET_TCP_RECOVERY_TIMEOUT:
            __GrowWindow(record, acknowledged);
            if (NetTcpSequenceIsAfter(record->SendUnacknowledged, record->RecoveryPoint)) {
                record->Recovery = NET_TCP_RECOVERY_NONE;
            }
            break;
        default:
            __GrowWindow(record, acknowledged);
            // recover follows at a distance that still allows a fast
            // retransmit of the segment at SND.UNA. Otherwise it would count
            // as later than SND.UNA again after 2 GiB without a loss, since
            // sequence numbers wrap.
            if (NetTcpSequenceIsAfter(record->SendUnacknowledged, NetTcpSequenceAdd(record->RecoveryPoint, 1))) {
                record->RecoveryPoint = NetTcpSequenceAdd(record->SendUnacknowledged, (uint32_t)-2);
            }
            break;
    }
    if (record->CongestionWindow > NET_TCP_MAX_CONGESTION_WINDOW) {
        record->CongestionWindow = NET_TCP_MAX_CONGESTION_WINDOW;
    }
    return restart;
}

void
NetTcpCongestionDuplicate(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record)
{
    record->DuplicateAcks++;
    if (record->Recovery == NET_TCP_RECOVERY_FAST) {
        // Each duplicate means one more segment left the network (RFC 5681
        // section 3.2, step 4).
        record->CongestionWindow += record->SendMss;
        if (record->CongestionWindow > NET_TCP_MAX_CONGESTION_WINDOW) {
            record->CongestionWindow = NET_TCP_MAX_CONGESTION_WINDOW;
        }
        return;
    }
    if (record->DuplicateAcks != NET_TCP_DUPLICATE_ACK_THRESHOLD) {
        return;
    }
    // RFC 6582 section 3.2, step 2: only when the acknowledgment covers more
    // than recover, so the duplicates of segments that were sent before the
    // last recovery start no second one. The acknowledgment number is
    // SND.UNA here and covers up to SND.UNA less one. After a timeout recover
    // is SND.NXT less one, so its duplicates never pass this either.
    if (!NetTcpSequenceIsAfter(record->SendUnacknowledged, NetTcpSequenceAdd(record->RecoveryPoint, 1))) {
        return;
    }
    record->SlowStartThreshold = __HalfFlight(record);
    record->RecoveryPoint = NetTcpSequenceAdd(record->SendNext, (uint32_t)-1);
    record->CongestionWindow = record->SlowStartThreshold + NET_TCP_DUPLICATE_ACK_THRESHOLD * record->SendMss;
    record->AvoidanceBytes = 0;
    record->PartialAcks = 0;
    record->Recovery = NET_TCP_RECOVERY_FAST;
    __ResendFirst(record);
    tcp->Stats.FastRetransmits++;
}

void
NetTcpCongestionTimedOut(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record)
{
    // RFC 5681 equation 4: ssthresh = max(FlightSize / 2, 2 * SMSS). The
    // flight counts everything from SND.UNA to SND.NXT, which a deadline
    // that fires again finds unchanged, so the threshold stays where the
    // first timeout of the loss put it.
    record->SlowStartThreshold = __HalfFlight(record);
    record->CongestionWindow = record->SendMss;
    record->AvoidanceBytes = 0;

    // RFC 6582 section 3.2, step 4: recover is the highest sequence number
    // sent, and a fast recovery ends.
    record->RecoveryPoint = NetTcpSequenceAdd(record->SendNext, (uint32_t)-1);
    record->Recovery = NET_TCP_RECOVERY_TIMEOUT;
    record->DuplicateAcks = 0;

    // Everything in flight is sent again from SND.UNA (RFC 6298 section 5.4
    // for the first segment, the rest as the window grows again).
    record->ResendNext = record->SendUnacknowledged;
    record->ResendEnd = record->SendNext;
}

void
NetTcpCongestionRestartIdle(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record,
    _In_ uint64_t        now)
{
    uint32_t restart;

    if (record->SendUnacknowledged != record->SendNext || record->LastDataSent == NET_TIME_NONE ||
        now - record->LastDataSent <= record->RetransmitTimeout) {
        return;
    }
    // RFC 5681 section 4.1: cwnd = min(RW, cwnd) with RW = min(IW, cwnd).
    // Linux halves the window for each idle retransmission time instead
    // (tcp_cwnd_restart).
    restart = __InitialWindow(tcp, record);
    if (record->CongestionWindow > restart) {
        record->CongestionWindow = restart;
    }
}
