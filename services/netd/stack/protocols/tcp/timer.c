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
 * The deadlines of a TCP record and its one timer queue entry.
 *
 * A record has three deadlines: retransmission, delayed acknowledgment and
 * life time. It has one entry in the timer queue for as long as it exists.
 * The entry is set to the earliest deadline, or parked far ahead while none is
 * set. A deadline that moves earlier moves the entry at once. A deadline that
 * moves later, which happens with every acknowledgment, leaves the entry
 * where it is: it fires at the old time, finds nothing due and is set to the
 * new earliest deadline.
 *
 * The retransmission time follows RFC 6298: 1 second before the first
 * sample, then the smoothed round trip plus four times its variation. Each
 * time the retransmission deadline fires the time doubles, up to its longest
 * value (section 5.5). A SYN or SYN-ACK is sent again from the timer. For
 * text or a FIN the timer only prepares the retransmission, and the end of
 * the pass sends it, since that reads the send buffer.
 *
 * The retransmission deadline is also the persist timer (RetransmitUse).
 * While the window of the peer holds everything back it fires for a window
 * probe, with the time doubled for each probe up to the longest value. A
 * deadline for segments in flight that fires against a window of zero turns
 * into the persist timer too. A deadline that fires with nothing in flight
 * lets a send that found no room try again.
 */

#include "tcp-private.h"
#include <ddk/utils.h>

/**
 * The entry.
 */

oserr_t
NetTcpAddTimer(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    NetTimerEvent_t event = {
        .Module = tcp->ModuleNumber,
        .Kind = NET_TCP_TIMER_RECORD,
        .TargetId = slot,
        .TargetGeneration = NetTcpGetGeneration(tcp, slot)
    };
    oserr_t         oserr;

    oserr = NetTimerSchedule(tcp->Services.Timers, NET_TCP_TIMER_PARKED, &event, &record->Timer);
    if (oserr != OS_EOK) {
        // OS_EBUSY when the timer queue is full. Its size must cover every
        // record of every module that keeps one.
        ERROR("NET-TCP: the timer queue has no room for the entry of record %u: %u", slot, oserr);
        return oserr;
    }
    record->TimerDeadline = NET_TCP_TIMER_PARKED;
    return OS_EOK;
}

void
NetTcpRemoveTimer(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    oserr_t         oserr;

    if (record->TimerDeadline == NET_TIME_NONE) {
        return;
    }
    oserr = NetTimerCancel(tcp->Services.Timers, &record->Timer);
    if (oserr != OS_EOK) {
        // The entry of a record leaves the queue only here, in the timer
        // event and at quiesce, and each of them clears TimerDeadline.
        ERROR("NET-TCP: removing the timer entry of record %u failed: %u", slot, oserr);
    }
    record->TimerDeadline = NET_TIME_NONE;
}

// Returns the earliest of the three deadlines of a record, or
// NET_TCP_TIMER_PARKED when none is set.
static uint64_t
__EarliestDeadline(
    _In_ const NetTcpRecord_t* record)
{
    uint64_t earliest = NET_TCP_TIMER_PARKED;

    if (record->RetransmitDeadline < earliest) {
        earliest = record->RetransmitDeadline;
    }
    if (record->AckDeadline < earliest) {
        earliest = record->AckDeadline;
    }
    if (record->LifeDeadline < earliest) {
        earliest = record->LifeDeadline;
    }
    return earliest;
}

void
NetTcpUpdateTimer(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint64_t        earliest;
    oserr_t         oserr;

    // No entry between the moment it fired and the call that puts it back,
    // and none after quiesce.
    if (record->TimerDeadline == NET_TIME_NONE) {
        return;
    }

    // A later deadline leaves the entry where it is. It fires early, finds
    // nothing due and moves then.
    earliest = __EarliestDeadline(record);
    if (earliest >= record->TimerDeadline) {
        return;
    }

    oserr = NetTimerUpdate(tcp->Services.Timers, &record->Timer, earliest);
    if (oserr != OS_EOK) {
        // The entry is in the queue while TimerDeadline is set, so this is a
        // fault of the module.
        ERROR("NET-TCP: moving the timer entry of record %u failed: %u", slot, oserr);
        return;
    }
    record->TimerDeadline = earliest;
}

/**
 * Deadlines.
 */

void
NetTcpStartRetransmit(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (record->RetransmitDeadline != NET_TIME_NONE) {
        return;
    }
    record->RetransmitDeadline = now + record->RetransmitTimeout;
    record->RetransmitUse = NET_TCP_RETRANSMIT_SEGMENTS;
    NetTcpUpdateTimer(tcp, slot);
}

void
NetTcpStopRetransmit(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    // A later deadline (none at all) leaves the entry as it is.
    record->RetransmitDeadline = NET_TIME_NONE;
    record->RetransmitUse = NET_TCP_RETRANSMIT_SEGMENTS;
    record->Retries = 0;
}

void
NetTcpStartPersist(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint64_t        interval = record->RetransmitTimeout;
    uint32_t        i;

    if (record->RetransmitDeadline != NET_TIME_NONE) {
        return;
    }
    // The peer had nothing to answer while the connection was idle, so its
    // silence counts from the start of the persist timer at the earliest.
    if (record->Retries == 0) {
        record->PeerSilentSince = now;
    }
    // The time between two probes doubles with each probe (RFC 9293 section
    // 3.8.6.1), up to the longest retransmission time. The retransmission
    // time itself stays, as Linux keeps icsk_rto (tcp_probe0_when).
    for (i = 0; i < record->Retries && interval < tcp->Config.RetransmitMaxNanoseconds; i++) {
        interval *= 2;
    }
    if (interval > tcp->Config.RetransmitMaxNanoseconds) {
        interval = tcp->Config.RetransmitMaxNanoseconds;
    }
    record->RetransmitDeadline = now + interval;
    record->RetransmitUse = NET_TCP_RETRANSMIT_PERSIST;
    NetTcpUpdateTimer(tcp, slot);
}

void
NetTcpEndPersist(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (record->RetransmitUse != NET_TCP_RETRANSMIT_PERSIST) {
        return;
    }
    NetTcpStopRetransmit(tcp, slot);
    if (record->SendUnacknowledged != record->SendNext) {
        NetTcpStartRetransmit(tcp, slot, now);
    }
}

void
NetTcpSetLifeDeadline(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  lifetime,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    record->LifeDeadline = now + lifetime;
    NetTcpUpdateTimer(tcp, slot);
}

void
NetTcpClearDeadlines(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    record->RetransmitDeadline = NET_TIME_NONE;
    record->AckDeadline = NET_TIME_NONE;
    record->LifeDeadline = NET_TIME_NONE;
    record->Retries = 0;
    record->TimedSince = NET_TIME_NONE;
}

void
NetTcpAddRoundTrip(
    _In_ NetTcp_t*       tcp,
    _In_ NetTcpRecord_t* record,
    _In_ uint64_t        sample)
{
    uint64_t difference;
    uint64_t timeout;

    // RFC 6298 section 2.2 for the first sample, section 2.3 for the others,
    // with alpha 1/8 and beta 1/4. The variation is updated with the old
    // smoothed value, as the RFC orders it.
    if (record->RoundTrip == 0) {
        record->RoundTrip = sample;
        record->RoundTripVariance = sample / 2;
    } else {
        difference = record->RoundTrip > sample ? record->RoundTrip - sample : sample - record->RoundTrip;
        record->RoundTripVariance = (3 * record->RoundTripVariance + difference) / 4;
        record->RoundTrip = (7 * record->RoundTrip + sample) / 8;
    }

    // RTO = SRTT + max(G, 4 * RTTVAR). The clock of the stack counts
    // nanoseconds, so the granularity G is left out, and the shortest time
    // stands in for it.
    timeout = record->RoundTrip + 4 * record->RoundTripVariance;
    if (timeout < tcp->Config.RetransmitMinNanoseconds) {
        timeout = tcp->Config.RetransmitMinNanoseconds;
    }
    if (timeout > tcp->Config.RetransmitMaxNanoseconds) {
        timeout = tcp->Config.RetransmitMaxNanoseconds;
    }
    record->RetransmitTimeout = timeout;
}

/**
 * The timer event.
 */

// Tells how often the segment that the retransmission deadline guards may be
// sent again: the SYN of a connect, the SYN-ACK of a listener's connection,
// or text and the FIN.
static uint32_t
__RetryLimit(
    _In_ NetTcp_t*             tcp,
    _In_ const NetTcpRecord_t* record)
{
    if (record->SendUnacknowledged == record->InitialSendSequence) {
        return record->OpenKind == NET_TCP_OPEN_ACTIVE ? tcp->Config.SynRetries : tcp->Config.SynAckRetries;
    }
    return tcp->Config.DataRetries;
}

// The status of a connection whose retries ran out. A connect whose last SYN
// failed because the neighbor did not answer reports that (design section 5).
static oserr_t
__GiveUpStatus(
    _In_ const NetTcpRecord_t* record)
{
    if (record->State == NET_TCP_STATE_SYN_SENT && record->LastSegmentStatus == OS_EHOSTUNREACHABLE) {
        return OS_EHOSTUNREACHABLE;
    }
    return OS_ETIMEOUT;
}

// The persist timer fired, or a deadline for segments in flight fired
// against a window of zero: a probe goes at the end of the pass. Such a
// probe is never counted against DataRetries, since a peer that announces a
// window of zero is alive. The connection only fails when the peer answered
// nothing at all for longer than RetransmitMaxNanoseconds. Linux waits twice
// its longest retransmission time for segments in flight
// (tcp_rtx_probe0_timed_out), and counts unanswered probes when nothing is
// in flight (tcp_probe_timer).
static void
__OnProbe(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    if (now - record->PeerSilentSince > tcp->Config.RetransmitMaxNanoseconds) {
        tcp->Stats.RetriesExhausted++;
        NetTcpEndConnection(tcp, slot, OS_ETIMEOUT, now);
        return;
    }
    record->Retries++;
    NetTcpStartPersist(tcp, slot, now);
    NetTcpMarkPass(tcp, slot, NET_TCP_PASS_PROBE);
}

// Sends the oldest unacknowledged SYN, SYN-ACK, text or FIN again, with the
// retransmission time doubled (RFC 6298 sections 5.4 to 5.6), or ends the
// connection when the retries ran out. Text and the FIN are sent again from
// SND.UNA as the congestion window allows, which the end of the pass does.
// A persist deadline and a deadline against a window of zero send a probe
// instead.
static void
__OnRetransmit(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];
    uint64_t        timeout;

    record->RetransmitDeadline = NET_TIME_NONE;
    if (record->RetransmitUse == NET_TCP_RETRANSMIT_PERSIST) {
        __OnProbe(tcp, slot, now);
        return;
    }
    if (record->SendUnacknowledged == record->SendNext) {
        // Nothing is in flight: everything was acknowledged meanwhile, or a
        // send was held back (__BlockSend). Trying again costs nothing and is
        // no loss, so no retry is counted and the congestion window stays.
        NetTcpMarkPass(tcp, slot, NET_TCP_PASS_SEND);
        return;
    }
    if (record->SendUnacknowledged != record->InitialSendSequence && record->SendWindow == 0) {
        record->Retries = 0;
        __OnProbe(tcp, slot, now);
        return;
    }

    if (record->Retries >= __RetryLimit(tcp, record)) {
        tcp->Stats.RetriesExhausted++;
        NetTcpEndConnection(tcp, slot, __GiveUpStatus(record), now);
        return;
    }

    record->Retries++;
    timeout = record->RetransmitTimeout * 2;
    record->RetransmitTimeout = timeout < tcp->Config.RetransmitMaxNanoseconds ?
                                timeout : tcp->Config.RetransmitMaxNanoseconds;
    // Karn's rule: a segment that was sent twice gives no round trip sample.
    record->TimedSince = NET_TIME_NONE;
    tcp->Stats.Retransmissions++;

    if (record->SendUnacknowledged == record->InitialSendSequence) {
        record->HandshakeRetries++;
        NetTcpSendSyn(tcp, slot, now);
        return;
    }
    // The end of the pass sends the oldest segment again. The deadline starts
    // here, since nothing may leave then: a segment may wait for the link
    // address, or the window of the peer may close before the end of the pass.
    NetTcpCongestionTimedOut(tcp, record);
    NetTcpStartRetransmit(tcp, slot, now);
    NetTcpMarkPass(tcp, slot, NET_TCP_PASS_SEND);
}

// Ends the life of a record: an incoming connection that the layer left
// waiting, a record in FIN-WAIT-2 without a socket, or TIME-WAIT.
static void
__OnLifeEnd(
    _In_ NetTcp_t* tcp,
    _In_ uint32_t  slot,
    _In_ uint64_t  now)
{
    NetTcpRecord_t* record = &tcp->Records[slot];

    record->LifeDeadline = NET_TIME_NONE;
    if (record->SocketState == NET_TCP_SOCKET_WAITING || record->SocketState == NET_TCP_SOCKET_OFFERED) {
        tcp->Stats.IncomingExpired++;
        NetTcpFreeRecord(tcp, slot);
        return;
    }
    if (record->State == NET_TCP_STATE_TIME_WAIT) {
        NetTcpFinishConnection(tcp, slot, now);
        return;
    }
    if (record->State == NET_TCP_STATE_FIN_WAIT_2 && record->SocketState == NET_TCP_SOCKET_DETACHED) {
        // The peer never sent its FIN. Nobody waits for it, so the record
        // goes without a segment, as in Linux.
        NetTcpFreeRecord(tcp, slot);
        return;
    }
    WARNING("NET-TCP: the life deadline of record %u fired in state %u", slot, record->State);
}

void
NetTcpOnTimer(
    _In_ void*                  context,
    _In_ uint64_t               now,
    _In_ const NetTimerEvent_t* event)
{
    NetTcp_t*       tcp = context;
    uint32_t        slot = (uint32_t)event->TargetId;
    uint64_t        generation = event->TargetGeneration;
    NetTcpRecord_t* record;
    oserr_t         oserr;

    // Quiesce took every entry out of the queue, so none should fire.
    if (tcp->State != NET_TCP_MODULE_RUNNING) {
        return;
    }
    if (event->Kind != NET_TCP_TIMER_RECORD || event->TargetId >= tcp->Config.MaxSockets ||
        !NetTcpIsCurrent(tcp, slot, generation)) {
        // A freed record takes its entry out of the queue, so this is a
        // fault of the module.
        ERROR("NET-TCP: a timer event names no record (slot %llu)", (unsigned long long)event->TargetId);
        return;
    }

    // The entry left the queue when it fired. It goes back first, parked, so
    // the work below cannot lose its place to another module, for example to
    // the neighbor cache when a segment waits for ARP.
    record = &tcp->Records[slot];
    record->TimerDeadline = NET_TIME_NONE;
    oserr = NetTcpAddTimer(tcp, slot);
    if (oserr != OS_EOK) {
        NetTcpEndConnection(tcp, slot, oserr, now);
        return;
    }

    // Each step may end the record, so the generation is checked after each.
    if (record->RetransmitDeadline <= now) {
        __OnRetransmit(tcp, slot, now);
    }
    if (NetTcpIsCurrent(tcp, slot, generation) && record->AckDeadline <= now) {
        // The acknowledgment goes out at the end of this pass, together with
        // anything else the pass adds.
        record->AckDeadline = NET_TIME_NONE;
        NetTcpMarkPass(tcp, slot, NET_TCP_PASS_ACK_NOW);
    }
    if (NetTcpIsCurrent(tcp, slot, generation) && record->LifeDeadline <= now) {
        __OnLifeEnd(tcp, slot, now);
    }
    if (NetTcpIsCurrent(tcp, slot, generation)) {
        NetTcpUpdateTimer(tcp, slot);
    }
}
