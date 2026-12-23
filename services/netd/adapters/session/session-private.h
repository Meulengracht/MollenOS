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
 * Private adapter session state and internal scheduler helpers.
 *
 * Internal header for the session core in adapters/session (session.c,
 * events.c, leases.c, batches.c, rx.c, tx.c and request-scheduler.c), excluded
 * from the public API. It holds the records of one port session, and the
 * functions the core uses to track session lifetime, slot state, retry timers,
 * and request scheduling. The session core knows nothing about the registry,
 * so this header must not include registry.h. The registry files include it
 * through registry-private.h.
 *
 * Everything here assumes single-threaded access per adapter. There are no
 * locks inside the adapter core, completions never fire reentrantly inside
 * another core call, and the packet path uses no extra synchronization. In
 * netd, the registry serializes calls under its lock (g_lock in
 * registry-lock.c). Host tests drive these functions directly on one thread.
 *
 * Core rules the adapter relies on:
 * - An active session talks to one driver and one session (ID + generation).
 *   Messages with any other identity are dropped.
 * - Packet leases only advance forward through their states unless a driver
 *   reply explicitly rejects a submission.
 * - Resent batches and control requests keep their original operation IDs,
 *   even though the transport sends them in a fresh Gracht message.
 * - Stop and close requests take priority over normal traffic and must finish
 *   before pool slots are reused or the session is freed.
 */
#ifndef __NETD_ADAPTER_SESSION_PRIVATE_H__
#define __NETD_ADAPTER_SESSION_PRIVATE_H__

#include <stdlib.h>
#include <string.h>

#include "lease.h"
#include "session.h"

// Default payload MTU in bytes when NET_ADAPTER_MTU_AUTO is configured.
#define NET_ADAPTER_MTU_DEFAULT 1500

/**
 * @brief Where one saved batch is between being sent and being retired.
 */
enum AdapterBatchState {
    // The entry holds no batch. This is zero, so a cleared entry is free.
    ADAPTER_BATCH_FREE = 0,
    // The batch was sent and the driver has not admitted it yet. It is sent
    // again when its deadline passes.
    ADAPTER_BATCH_SENT,
    // The driver admitted the batch, and Results holds the result of every
    // packet. The entry stays until the driver reports the batch retired.
    ADAPTER_BATCH_ADMITTED
};

/**
 * @brief Saved copy of a single TX or RX batch sent to the driver.
 *
 * Keeping the full request lets the scheduler resend the exact same batch if
 * no admission reply arrives. After the driver admits the batch, this entry
 * stays alive until the driver confirms it has retired it completely. That way
 * a late duplicate admission is checked against Results and cannot affect a
 * newer packet reusing the same slot.
 */
struct AdapterBatch {
    NetAdapterRequest_t    Request;
    oserr_t                Results[NET_ADAPTER_BATCH_MAX];
    uint64_t               Deadline;
    uint32_t               Attempts;
    enum AdapterBatchState State;
};

enum {
    NET_ADAPTER_TX = 0,
    NET_ADAPTER_RX = 1
};

/**
 * @brief Lease lookup table for one transfer direction (NET_ADAPTER_TX or NET_ADAPTER_RX).
 */
struct AdapterQueue {
    struct AdapterLease* Leases;
    uint32_t             Slots;
};

/**
 * @brief Transmit-specific state. QueueOrder assigns a rising sequence number to
 * each submitted frame so packets leave oldest first even as pool slots reuse
 * out of order.
 */
struct AdapterTx {
    uint64_t QueueOrder;
};

/**
 * @brief State of one backup RX copy buffer.
 * Copy buffers are allocated once per session. Sequence rises on every reuse and
 * stops at UINT64_MAX (never wrapping) so a stale release handle cannot free a
 * newer packet in the same slot.
 */
struct AdapterRxCopy {
    uint64_t Sequence;
    bool     Retained;
};

/**
 * @brief Receive-side limits, backup copy buffers, and statistics.
 */
struct AdapterRx {
    uint32_t Target;         // Desired number of RX buffers kept posted to the driver.
    uint32_t RetentionLimit; // Max RX pool slots the consumer may hold at once.
    uint32_t PoolRetained;   // RX pool slots currently held by the consumer.
    uint64_t RetryAt;        // Earliest monotonic timestamp (ms) to post new RX batches after a rejection.
    uint32_t Failures;       // Consecutive RX batches where the driver rejected every buffer.
    
    // Backup copy buffers allocated up front. Used once the consumer holds
    // RetentionLimit pool slots so the original pool slot returns to the driver.
    struct {
        uint32_t              Count;
        uint32_t              Retained;
        struct AdapterRxCopy* Entries;
        unsigned char*        Bytes;
    } Copy;
    
    uint64_t FallbackCopies; // Frames copied to backup buffers.
    uint64_t Dropped;        // Frames that no consumer took (see NetAdapterDeliverReceive).
};

/**
 * @brief Tracks batches sent to the driver and how far the driver has progressed.
 *
 * Batch IDs increase one by one from NextBatch, and the driver admits them in
 * order. Admitted tracks the highest gap-free batch ID the driver accepted.
 * Retired tracks the highest batch ID the driver has completely finished with,
 * freeing those window slots for reuse. Highest records the newest completion
 * sequence reported by the driver so gaps can trigger a drain.
 */
struct AdapterWindow {
    struct AdapterBatch Batches[NET_ADAPTER_WINDOW_MAX];
    uint32_t            Size;
    uint32_t            BatchSize;
    uint64_t            Run;
    uint64_t            NextBatch;
    uint64_t            Admitted;
    uint64_t            Retired;
    uint64_t            Highest;
    bool                PreferRx;
};

/**
 * @brief Tracks the single control request allowed in flight, plus a scratch
 * buffer for building one-way ACK and drain requests.
 */
struct AdapterControl {
    NetAdapterRequest_t Request;
    NetAdapterRequest_t Output; // Scratch buffer for one-way ACK and drain requests.
    uint64_t            NextSerial;
    uint64_t            Deadline;
    uint32_t            Attempts;
    bool                Pending;
};

/**
 * @brief Tracks the last acknowledgement sent to the driver and its retry timer.
 * Sending an ACK lets the driver drop its saved copies of batches and packet
 * completions we have already handled.
 */
struct AdapterAck {
    struct ctt_netadapter_ack Sent;
    uint64_t                  Deadline;
    uint32_t                  Attempts;
};

/**
 * @brief Where a completion drain is.
 */
enum AdapterDrainState {
    // No drain is running.
    ADAPTER_DRAIN_IDLE = 0,
    // The drain request was sent. Completion chunks and the end marker are
    // still expected. The request is sent again when its deadline passes.
    ADAPTER_DRAIN_SENT,
    // The end marker arrived. The drain is over once every completion up to
    // Through is processed.
    ADAPTER_DRAIN_ENDED
};

/**
 * @brief Why the active or last drain was started.
 */
enum AdapterDrainReason {
    // The poll interval passed. Nothing pointed to a lost event.
    ADAPTER_DRAIN_POLL = 0,
    // Completions were missing, a stop needed them, or the drain before this one
    // was not finished in time. Other events of the driver can be lost as well.
    ADAPTER_DRAIN_RECOVERY
};

/**
 * @brief Tracks an active completion drain request.
 *
 * A drain asks the driver to resend completion records after sequence After
 * when completions appear to be missing. The driver replies with one or more
 * completion chunks plus an end marker giving the final sequence (Through).
 * Because the end marker can arrive ahead of or behind the chunks, both are
 * tracked separately.
 *
 * Needed is a request next to the state. It is set when completions are
 * missing or a stop needs them, also while a drain is running. The next drain
 * then starts as soon as none is running.
 */
struct AdapterDrain {
    uint64_t                Id;           // Request ID of the active or last drain.
    uint64_t                After;        // Ask for completions strictly newer than this sequence.
    uint64_t                Through;      // Final sequence covered by this drain, from the end marker.
    uint64_t                SeenThrough;  // Highest sequence seen in completion chunks for this drain.
    uint64_t                Highest;      // Driver's newest completion sequence when the drain ended.
    uint64_t                Deadline;     // Monotonic timestamp (ms) when this drain times out and retries.
    uint64_t                NextPoll;     // Time (ms) of the next poll while the driver holds TX packets.
    uint64_t                NextIdlePoll; // Time (ms) of the next poll while the driver only holds RX buffers.
    uint32_t                Attempts;     // Retry counter for the current drain.
    enum AdapterDrainState  State;
    enum AdapterDrainReason Reason;       // Why the active or last drain was started.
    bool                    Needed;       // True when missing completions or stop logic require a new drain.
};

/**
 * @brief How far the stop of the current run has come. NetAdapterStart sets
 * it back for the next run.
 */
enum AdapterStopState {
    // Nobody asked to stop the run.
    ADAPTER_STOP_NONE = 0,
    // The caller asked to stop. The scheduler sends STOP_RUN once the driver
    // has answered every batch.
    ADAPTER_STOP_REQUESTED,
    // The driver answered STOP_RUN with StopBarrier. The run is stopped once
    // every completion up to the barrier is processed, acknowledged and
    // retired.
    ADAPTER_STOP_REPLIED
};

/**
 * @brief Caller requests recorded without blocking so the scheduler can act on
 * them on its next turn.
 */
struct AdapterIntent {
    uint64_t              StopBarrier;    // Last completion sequence the driver will emit for the stopping run.
    enum AdapterStopState Stop;           // How far the stop of the current run has come.
    bool                  CloseRequested; // Caller or transport asked to close the session.
    bool                  LinkNeeded;     // Need to query the link, after the session opened or a recovery drain ended.
    bool                  CountersNeeded; // Caller asked for fresh hardware traffic counters.
};

/**
 * @brief Full worker-side state for one network adapter port session.
 */
struct NetAdapterSession {
    uuid_t                Device;
    uuid_t                Driver;
    uint32_t              Port;
    uint32_t              Mtu;
    NetAdapterConfig_t    Config;
    NetAdapterCallbacks_t Callbacks;
    enum NetAdapterState  State;
    oserr_t               LastError;

    // Driver capabilities, session identity, link state, and cached counters.
    // Features holds the optional features the session enabled at open.
    struct ctt_netadapter_info     Info;
    uint64_t                       Features;
    struct ctt_netadapter_session  Session;
    struct ctt_netadapter_link     Link;
    struct ctt_netadapter_counters Counters;

    // Shared packet memory and slot tracking, kept until the driver confirms close.
    NetBufferManager_t* Buffers;

    // Indexed by direction (NET_ADAPTER_TX or NET_ADAPTER_RX).
    struct AdapterQueue Queues[2];
    struct AdapterTx    Tx;
    struct AdapterRx    Rx;

    struct AdapterWindow  Window;  // Active TX/RX batches waiting to be retired.
    struct AdapterControl Control; // Single pending control request, if any.
    struct AdapterAck     Ack;     // Last sent ACK and its retry timer.
    struct AdapterDrain   Drain;   // Completion recovery drain state.
    struct AdapterIntent  Intent;  // Deferred caller requests for the scheduler.
};

/**
 * @brief Add interval to now, capping at UINT64_MAX instead of wrapping around.
 *
 * The scheduler uses deadlines to spot lost requests, batches, ACKs, and drains.
 * Time comes from a monotonic clock that never goes backwards. Wrapping around
 * would place the deadline in the past and trigger immediate retries.
 *
 * @param now Current monotonic time in milliseconds.
 * @param interval Delay to add in milliseconds.
 * @return now + interval, or UINT64_MAX if the sum would overflow.
 */
static inline uint64_t
__NetAdapterDeadline(
    _In_ uint64_t now,
    _In_ uint32_t interval)
{
    return now > UINT64_MAX - interval ? UINT64_MAX : now + interval;
}

/**
 * @brief Start both intervals of the periodic completion poll again. Called when
 * a run starts and when a drain is over. Which of the two times counts depends
 * on the packets the driver holds, see __DrainPollTime in request-scheduler.c.
 *
 * @param adapter Adapter to update.
 * @param now Current monotonic time in milliseconds.
 */
static inline void
__NetAdapterRestartPolls(
    _In_ NetAdapterSession_t* adapter,
    _In_ uint64_t             now)
{
    adapter->Drain.NextPoll = __NetAdapterDeadline(now, adapter->Config.PollMilliseconds);
    adapter->Drain.NextIdlePoll = __NetAdapterDeadline(now, adapter->Config.IdlePollMilliseconds);
}

/**
 * @brief Verify that a packet handle belongs to this adapter and uses the
 * expected backing storage (pool lease or backup RX copy).
 *
 * The packet identity stores either a pool lease or a copy slot inside a union.
 * Checking the tag first prevents reading the wrong union member or accepting a
 * packet from another adapter.
 *
 * @param adapter Adapter that should own the packet.
 * @param identity Packet identity to inspect.
 * @param backing Expected backing storage type.
 * @return true if adapter and identity match backing, false otherwise.
 */
static inline bool
___PacketHasBacking(
    _In_ const NetAdapterSession_t*        adapter,
    _In_ const NetAdapterPacketIdentity_t* identity,
    _In_ enum NetAdapterPacketBacking      backing)
{
    if (!adapter || !identity) {
        return false;
    }
    return identity->Owner == adapter && identity->Backing == backing;
}

/**
 * @brief Free a closed adapter's buffer pools, lease arrays, and RX copy slots
 * once callers have returned every held packet.
 *
 * Runs when close finishes, and again each time a caller releases or cancels a
 * held packet so the final return triggers cleanup. Does nothing if the adapter
 * is not CLOSED or if any packets are still held.
 *
 * @param adapter Adapter whose buffers may be ready to free.
 */
__EXTERN void
NetAdapterReclaimClosedBuffers(
    _In_ NetAdapterSession_t* adapter);

/**
 * @brief Deliver a completed RX frame to the consumer callbacks.
 *
 * If ReceivePacket is set and the consumer holds fewer than RetentionLimit pool
 * slots, offer the pool slot directly. If accepted, the slot stays held until
 * NetAdapterRxRelease. Past that limit, copy the frame into a backup RX copy
 * slot and offer that copy instead. If ReceivePacket is unset, declines, or
 * no copy slot is free, increment Rx.Dropped. The caller then gives the pool
 * slot back to the driver.
 *
 * @param adapter Adapter that received the frame.
 * @param entry Lease entry for the RX pool slot.
 * @param view CPU view of the completed RX buffer.
 * @return true if the consumer kept the pool slot itself, false if the pool
 *         slot can return to the pool right away.
 */
__EXTERN bool
NetAdapterDeliverReceive(
    _In_ NetAdapterSession_t*   adapter,
    _In_ struct AdapterLease*   entry,
    _In_ const NetBufferView_t* view);

/**
 * @brief Check whether a driver UUID and session match this adapter's active
 * session (nonzero session ID, same ID, same generation).
 * Used to drop stale messages left over from earlier sessions or drivers.
 *
 * @param adapter Adapter to check against.
 * @param driver Source driver UUID.
 * @param session Session ID and generation from the incoming message.
 * @return true if all fields match an active session, false otherwise.
 */
__EXTERN bool
NetAdapterMatchesSession(
    _In_ const NetAdapterSession_t*           adapter,
    _In_ uuid_t                               driver,
    _In_ const struct ctt_netadapter_session* session);

/**
 * @brief Record a fatal adapter error and begin tearing down the session.
 *
 * Saves status in LastError and drops any pending control request. If a driver
 * session is open, requests a close and moves to CLOSING so the driver confirms
 * before buffers are freed. Without an open session, moves straight to FAILED.
 * The failure is logged with the state and the error. The caller logs what
 * went wrong before it calls this.
 *
 * @param adapter Adapter that hit the error.
 * @param status Error code to record.
 */
__EXTERN void
NetAdapterMarkFailed(
    _In_ NetAdapterSession_t* adapter,
    _In_ oserr_t              status);

/**
 * @brief Quarantine the session after an OPEN or CLOSE that was not settled.
 *
 * The driver may have a session that netd does not know, or may still use the
 * shared buffers of one that netd tried to close. The session therefore sends
 * nothing more and keeps its buffers until the driver has ended
 * (NetAdapterDriverEnded). The quarantine is logged with the last control
 * request. The caller logs what went wrong before it calls this.
 *
 * @param adapter Adapter to quarantine.
 * @param status Error code to record.
 */
__EXTERN void
NetAdapterQuarantine(
    _In_ NetAdapterSession_t* adapter,
    _In_ oserr_t              status);

/**
 * @brief Look up the worker's lease entry matching a pool lease.
 *
 * Validates that the lease matches the current session ID and generation, has
 * a valid direction, points to an active slot, and matches the slot's current
 * sequence number.
 *
 * @param adapter Adapter holding the lease tables.
 * @param lease Pool lease to look up.
 * @return Matching lease entry, or null if invalid or stale.
 */
__EXTERN struct AdapterLease*
NetAdapterFindLease(
    _In_ NetAdapterSession_t*    adapter,
    _In_ const NetBufferLease_t* lease);

/**
 * @brief Look up and validate a pool-backed packet handle returned by a caller.
 * Checks adapter match, pool backing, transfer direction, session, sequence,
 * and expected lease state.
 *
 * @param adapter Adapter expected to own the packet.
 * @param identity Packet identity from NetAdapterTxPacket_t or NetAdapterRxPacket_t.
 * @param direction Expected direction (TX or RX).
 * @param state Expected lease state (for example TX_BUILDING or RX_RETAINED).
 * @return Matching lease entry, or null if any check fails.
 */
__EXTERN struct AdapterLease*
NetAdapterFindPacketLease(
    _In_ NetAdapterSession_t*              adapter,
    _In_ const NetAdapterPacketIdentity_t* identity,
    _In_ enum ctt_netadapter_direction     direction,
    _In_ enum AdapterLeaseState            state);

/**
 * @brief Settle a worker-managed lease and return its slot to the pool.
 *
 * For TX, invokes Transmitted with status. For RX, when receive is true and
 * status is OS_EOK, delivers the packet to the consumer first. If the consumer
 * keeps the pool slot directly, the slot stays held. Otherwise the pool slot
 * is released and cleared. Rejects leases held by callers (OS_EEXISTS for kept
 * RX packets, OS_EBUSY for TX_BUILDING or FREE entries).
 *
 * @param adapter Adapter owning the lease.
 * @param entry Lease entry to settle.
 * @param status Final status for the transfer.
 * @param receive true to deliver successful RX frames to the consumer, false to
 *                skip delivery (used during close or rejection).
 * @return OS_EOK on success, or an error code if the state refuses release.
 */
__EXTERN oserr_t
NetAdapterReleaseLease(
    _In_    NetAdapterSession_t* adapter,
    _InOut_ struct AdapterLease* entry,
    _In_    oserr_t              status,
    _In_    bool                 receive);

/**
 * @brief Settle and release a lease whose completion has already been recorded
 * in the buffer manager.
 * Suppresses RX delivery once CloseRequested is set.
 *
 * @param adapter Adapter owning the lease.
 * @param lease Pool lease from NetBuffersComplete or NetBuffersAdmission.
 * @return OS_EOK on success, OS_EPROTOCOL if not found or incomplete, or a
 *         release error.
 */
__EXTERN oserr_t
NetAdapterReleaseCompletedLease(
    _In_ NetAdapterSession_t*    adapter,
    _In_ const NetBufferLease_t* lease);

/**
 * @brief Validate and record one completion event from the driver.
 * Ignores duplicate completions cleanly and waits for an earlier admission
 * reply if the completion arrived first. Once ready, settles and releases the
 * lease.
 *
 * @param adapter Adapter receiving the completion.
 * @param completion Completion record from the driver.
 * @return OS_EOK when processed or waiting on admission, OS_EBUSY if earlier
 *         completions are missing, or OS_EPROTOCOL on invalid data.
 */
__EXTERN oserr_t
NetAdapterCompletePacket(
    _In_ NetAdapterSession_t*                    adapter,
    _In_ const struct ctt_netadapter_completion* completion);

/**
 * @brief Size and allocate the TX and RX buffer pools, lease tables, and backup
 * RX copy slots after OPEN succeeds.
 * Caps configured counts against driver limits and MemoryBudget, and keeps RX
 * below max_unacked_completions so receive buffers never starve TX completions.
 *
 * @param adapter Adapter that just finished OPEN.
 * @return OS_EOK on success, OS_EPROTOCOL or OS_ENOTSUPPORTED for unusable
 *         driver limits, OS_EOVERFLOW if MemoryBudget is too small, or OS_EOOM.
 */
__EXTERN oserr_t
NetAdapterSetupBuffers(
    _InOut_ NetAdapterSession_t* adapter);

/**
 * @brief Cancel all TX frames still sitting in the local queue (ADAPTER_LEASE_QUEUED).
 * Reports OS_ECANCELLED via Transmitted and returns each slot to the pool.
 * Packets already packed into a batch (PREPARED) are left alone until settled
 * by a completion or session close.
 *
 * @param adapter Adapter whose queued TX frames should be cancelled.
 */
__EXTERN void
NetAdapterCancelQueued(
    _InOut_ NetAdapterSession_t* adapter);

/**
 * @brief Pack queued TX frames or fresh RX slots into a batch request.
 *
 * For RX, acquires free slots until active RX buffers reach Rx.Target. For TX,
 * picks queued frames oldest first by Order. Each packet transitions to
 * PREPARED before returning so it stays protected if sending fails.
 *
 * @param adapter Adapter building the batch.
 * @param rx true for an RX refill batch, false for a TX batch.
 * @param request Batch request struct to populate.
 * @return OS_EOK when at least one packet was added, OS_ENOENT if no packets
 *         are available to send, OS_EOVERFLOW if NextBatch ran out, or an
 *         error from the buffer manager.
 */
__EXTERN oserr_t
NetAdapterBuildBatch(
    _In_    NetAdapterSession_t* adapter,
    _In_    bool                 rx,
    _InOut_ NetAdapterRequest_t* request);

/**
 * @brief Find a stored batch in Window.Batches by its batch ID.
 * Used to match incoming admission events and resend overdue batches. Returns
 * null once the driver retires the batch and frees its slot.
 *
 * @param adapter Adapter holding the batch window.
 * @param id Batch ID to search for.
 * @return Matching batch slot, or null if not found.
 */
__EXTERN struct AdapterBatch*
NetAdapterFindBatch(
    _In_ NetAdapterSession_t* adapter,
    _In_ uint64_t             id);


#endif
