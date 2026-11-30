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
 * Private records of the bridge, shared by its source files. Code outside the
 * bridge must use bridge.h and never include this file.
 *
 * The source files of the bridge:
 *
 *   bridge.c       creating and destroying the bridge, the hook table for
 *                  the adapter registry, the fault path, pushing records to
 *                  the queues, waking the stack worker, stopping admission,
 *                  the idle check and the statistics
 *   ports.c        the port entries: the state, carrier and removal hooks
 *                  of the adapters, how the stack worker reads them, and the
 *                  checks and counts that the receive path needs of them
 *   rx.c           received buffers: the receive hook, handing them to
 *                  the packet layer, and the return work source that gives
 *                  them back to the adapter
 *   tx.c           the transmit records: taking, submitting, finishing,
 *                  cancelling and freeing one, its cookie, and the admission
 *                  of frames
 *   egress.c       frames that wait for an adapter: the egress work source,
 *                  which picks the next frame and hands it to the adapter,
 *                  and cancelling the frames that still wait
 *   tx-results.c   the transmit result hook, and the result work source
 *                  that delivers results, retries a failed cancel and frees a
 *                  transmit record
 *
 * Who may touch a field is part of its definition below. Fields of the hook
 * side are only used by the hooks, fields of the stack worker only by the
 * worker functions, and the fields that both sides read are atomics with the
 * ordering described next to them. The rules of the hook side are in bridge.h.
 */

#ifndef __NETD_BRIDGE_BRIDGE_PRIVATE_H__
#define __NETD_BRIDGE_BRIDGE_PRIVATE_H__

#include "bridge.h"
#include "../util/gate.h"
#include "../util/indexlist.h"
#include "../util/ring.h"
#include "../util/slot.h"
#include "../util/testhook.h"
#include <stdatomic.h>

// Where a receive record is on its way from the adapter and back. The hook
// side sets READY when it fills a free record. Every later change is made by
// the stack worker.
enum NetBridgeRxState {
    // On the free queue.
    NET_BRIDGE_RX_FREE = 0,
    // Filled, and waiting in the ready queue.
    NET_BRIDGE_RX_READY,
    // Handed out by NetBridgeRxNext. One import or one drop must follow, and
    // both check for this state.
    NET_BRIDGE_RX_TAKEN,
    // A packet of the packet layer reads the buffer.
    NET_BRIDGE_RX_IMPORTED,
    // Waiting in RxDropped or RxDroppedRetry for its return to the adapter.
    NET_BRIDGE_RX_DROPPED,
    // The adapter would not take it back. Kept for diagnostics, never reused.
    NET_BRIDGE_RX_RETURN_FAILED
};

/**
 * @brief One received buffer that the bridge holds for an adapter. The hook
 * side fills a record before it pushes the index to the ready queue. After
 * that only the stack worker uses the record, until it is back on the free
 * queue.
 */
typedef struct NetBridgeRxRecord {
    NetAdapterRxPacket_t  Token;
    uuid_t                Device;
    uint32_t              Port;
    uint64_t              InstanceId;
    // Index of the port entry that admitted the buffer.
    uint32_t              PortIndex;
    enum NetBridgeRxState State;
    uint64_t              RetryAt;
} NetBridgeRxRecord_t;

// Where a transmit record is, as the stack worker keeps track of it. Only the
// stack worker reads and writes it. See NetBridgeTxRecord_t.
enum NetBridgeTxState {
    NET_BRIDGE_TX_FREE = 0,
    // In an egress list, waiting for an adapter slot.
    NET_BRIDGE_TX_QUEUED,
    // The adapter took the frame. Its result comes through TxAdapterResults.
    NET_BRIDGE_TX_SUBMITTED,
    // The frame ended without a result of the adapter. Its status waits in
    // TxLocalResults.
    NET_BRIDGE_TX_DONE,
    // The frame ended, but its adapter slot could not be cancelled yet. The
    // cancel is tried again (NetBridgeTxCancelAdapterSlot).
    NET_BRIDGE_TX_CANCEL_PENDING,
    // The generation was used up. The record is never reused.
    NET_BRIDGE_TX_RETIRED
};

// Where a transmit is, as the hook side must see it to accept a result. It is
// kept in the identity of the record. See NetBridgeTxRecord_t.
enum NetBridgeTxPhase {
    NET_BRIDGE_TX_PHASE_IDLE = 0,
    NET_BRIDGE_TX_PHASE_QUEUED,
    // The adapter identity is stored and Submit is about to be, or is being,
    // called. A result may already arrive in this phase.
    NET_BRIDGE_TX_PHASE_SUBMITTING,
    NET_BRIDGE_TX_PHASE_SUBMITTED,
    // Submit failed. No result may follow.
    NET_BRIDGE_TX_PHASE_FAILED
};

// Layout of the identity of a transmit record (NetBridgeTxRecord_t.Identity).
// Bit 0 is set by the first result of a use, bits 1 to 3 hold the phase and
// bits 32 to 63 hold the generation of the use.
#define NET_BRIDGE_TX_IDENTITY_HAS_RESULT  1ULL
#define NET_BRIDGE_TX_IDENTITY_PHASE_SHIFT 1
#define NET_BRIDGE_TX_IDENTITY_PHASE_MASK  (7ULL << NET_BRIDGE_TX_IDENTITY_PHASE_SHIFT)

/**
 * @brief One frame on its way to an adapter, from NetBridgeTxEnqueue until its
 * result has been delivered to the completion function. Only tx.c changes the
 * state, the phase and the counters of a record. egress.c picks the record
 * that goes to the adapter next, and tx-results.c delivers the results.
 *
 * A record has two states, because the two sides need different things:
 *   State     is where the record is for the stack worker: queued, with the
 *             adapter, done, waiting for a cancel. Only the stack worker reads
 *             and writes it, so it is a plain field.
 *   Identity  holds the phase, the generation of the current use and the
 *             result flag in one atomic. The hook side must check the
 *             generation and the phase and set the flag in one compare and
 *             exchange, so a late or repeated result is never taken twice.
 *             Only the stack worker changes the phase and the generation, with
 *             release ordering, and only the hook side sets the flag.
 * The phase moves QUEUED, SUBMITTING, then SUBMITTED or FAILED, and back to
 * IDLE when the record is freed. The state follows the same steps, but also
 * tells the stack worker where the result waits.
 */
typedef struct NetBridgeTxRecord {
    atomic_uint_least64_t Identity;
    // The status the adapter reported. Written by the hook side before it
    // pushes the record to TxAdapterResults.
    atomic_int_least32_t  AdapterStatus;

    // Written by the stack worker before the SUBMITTING phase is published, and
    // read by the hook side. They are atomics, because a late repeated
    // result of an earlier use can read them while the record is being reused.
    atomic_uint_least32_t Device;
    atomic_uint_least32_t Port;
    atomic_uint_least64_t InstanceId;

    // Stack worker only.
    enum NetBridgeTxState   State;
    NetPacketRef_t          Frame;
    NetBindingRef_t         Binding;
    enum NetPacketClass     Class;
    // Where the result goes, as the caller of NetBridgeTxEnqueue named it.
    NetBridgeTxCompletion_t Completion;
    NetAdapterTxPacket_t    Token;
    // The status of a frame that ended without a result of the adapter.
    oserr_t                 LocalStatus;
    uint64_t                RetryAt;
} NetBridgeTxRecord_t;

// What a port entry is used for. Only the hook side reads and writes it.
// This is not the state of the adapter, which is published in PublishedState.
enum NetBridgePortState {
    // No device and port uses the entry.
    NET_BRIDGE_PORT_FREE = 0,
    // The entry describes a device and port whose received packets are refused,
    // because its adapter is not running or the device was removed.
    NET_BRIDGE_PORT_REFUSING,
    // The entry describes a running adapter, and its packets are taken.
    NET_BRIDGE_PORT_ACCEPTING
};

// Whether the stack worker has asked to give a port entry back for reuse.
enum NetBridgePortReleaseState {
    NET_BRIDGE_PORT_RELEASE_NONE = 0,
    // The worker is done with the instance of the entry. The entry is given
    // back once the interface of its device and port is removed and no
    // received buffer of the instance is held.
    NET_BRIDGE_PORT_RELEASE_WAITING
};

// The release that waits on one port entry. Device, Port, InstanceId and
// Revision are those of the terminal lifecycle event the worker processed.
// Only the stack worker reads and writes it.
typedef struct NetBridgePortRelease {
    enum NetBridgePortReleaseState State;
    uuid_t                         Device;
    uint32_t                       Port;
    uint64_t                       InstanceId;
    uint64_t                       Revision;
} NetBridgePortRelease_t;

/**
 * @brief What the hook side publishes about one device and port. Revision is
 * odd while the values are being written. A reader copies the values and uses
 * them only if the revision was even and unchanged.
 */
typedef struct NetBridgePort {
    // Hook side only.
    enum NetBridgePortState State;
    uint64_t                InstanceId;

    // Identity is part of each published revision, including reuse of the entry.
    atomic_uint_least32_t   Device;
    atomic_uint_least32_t   Port;

    atomic_uint_least64_t   Revision;
    atomic_uint_least64_t   PublishedInstance;
    atomic_uint_least32_t   PublishedState;
    atomic_uint_least32_t   PublishedMtu;
    atomic_uint_least64_t   PublishedMac;
    atomic_uint_least32_t   PublishedCarrier;
    atomic_bool             PublishedRemoved;
    atomic_uint_least64_t   RemovalRevision;

    // True while the port entry sits in the lifecycle queue.
    atomic_bool             Queued;
    // The instance whose buffer could not be returned, or zero. Set by the stack
    // worker. Only that instance is refused, so a replacement driver on the same
    // device and port starts with a clean state.
    atomic_uint_least64_t   ReturnFailedInstance;
    // Received buffers of this port entry that the bridge still holds. Counted
    // up by the hook side and down by the stack worker. A port entry with
    // live buffers is never reused, so a buffer can always find its port entry
    // again.
    atomic_uint_least32_t   LiveRecords;
    // Only the exact terminal revision processed by the worker may be reused.
    // A later state or carrier update makes the release request stale.
    atomic_uint_least64_t   ReleaseRevision;

    // Stack worker only. The release the worker asked for that still waits.
    NetBridgePortRelease_t  Release;
} NetBridgePort_t;

// Counters of the hook side.
typedef struct NetBridgeHookCounters {
    atomic_uint_least64_t RxOffered;
    atomic_uint_least64_t RxAccepted;
    atomic_uint_least64_t RxRefusedFull;
    atomic_uint_least64_t RxRefusedStopped;
    atomic_uint_least64_t RxRefusedNoPort;
    atomic_uint_least64_t WakeFailures;
    atomic_uint_least64_t TxHooksStale;
    atomic_uint_least64_t TxHooksDuplicate;
    atomic_uint_least64_t TxHooksUnexpected;
    atomic_uint_least64_t LifecycleDropped;
} NetBridgeHookCounters_t;

// Whether the bridge takes new work. The state only moves forward: from
// admitting to stopped or faulted, and from stopped to faulted. A fault is
// final, so stopping a faulted bridge leaves it faulted.
enum NetBridgeState {
    // New transmits and received buffers are taken.
    NET_BRIDGE_ADMITTING = 0,
    // NetBridgeStopAdmission was called. Nothing new is taken, and the work
    // in flight runs to its end.
    NET_BRIDGE_STOPPED,
    // NetBridgeFault found an inconsistency. Nothing new is taken, and the
    // records are kept as they are.
    NET_BRIDGE_FAULTED
};

struct NetBridge {
    NetBridgeConfig_t           Config;
    // The packet context and the interface table of the stack, given at
    // creation. Stack worker only.
    NetPacketContext_t*         Packets;
    NetInterfaceTable_t*        Interfaces;
    // Holds an enum NetBridgeState. New transmits are refused in every state
    // but NET_BRIDGE_ADMITTING. The stack worker stops the bridge, either side
    // can fault it, and NetBridgeIsFaulted may run on another thread, so the
    // state is an atomic.
    atomic_int                  State;
    // Admission of received buffers (see util/gate.h). Every hook is
    // inside the gate while it runs NetBridgeOfferRx, so the bridge can tell
    // when none is left that could still take a record. The gate is closed
    // when the bridge is stopped or faulted.
    NetGate_t                   RxGate;
    NetBridgeHookCounters_t     Hook;
    NetBridgeStats_t            Worker;

    NetBridgePort_t             Ports[NET_BRIDGE_MAX_PORTS];
    NetRing_t                   Lifecycle;

    NetBridgeRxRecord_t*        Rx;
    NetRing_t                   RxReady;
    NetRing_t                   RxFree;
    // Dropped buffers that wait for their return to the adapter. RxDropped
    // holds those that were never tried. RxDroppedRetry holds those whose
    // return failed for a while, in the order of their retry times.
    NetRing_t                   RxDropped;
    NetRing_t                   RxDroppedRetry;

    NetBridgeTxRecord_t*        Tx;
    uint32_t*                   TxFree;
    uint32_t                    TxFreeCount;
    uint32_t                    TxInUse;
    // The arrays below have one element per interface slot, which is the slot
    // of NetInterfaceRef_t and not the index of a port entry.
    //
    // Records in use per interface slot, for data and for control frames.
    uint32_t                    TxDataInUse[NET_BRIDGE_MAX_INTERFACES];
    uint32_t                    TxControlInUse[NET_BRIDGE_MAX_INTERFACES];
    uint32_t                    TxCancelPending;
    // Frames waiting for the adapter, one first-in first-out list per interface
    // slot and packet class. An interface whose adapter is busy is skipped until
    // its own retry time, so it cannot hold up the others, and each interface
    // keeps its order. EgressLinks has one entry per transmit record and holds
    // the place of the record in its list. A record is in one list at most.
    NetIndexList_t              Egress[NET_BRIDGE_MAX_INTERFACES][NET_PACKET_CLASS_COUNT];
    NetIndexLink_t*             EgressLinks;
    // True if the last frame taken from the interface was a control frame.
    bool                        EgressLastControl[NET_BRIDGE_MAX_INTERFACES];
    uint64_t                    EgressBusyUntil[NET_BRIDGE_MAX_INTERFACES];
    // The interface slot that is looked at first, so interfaces take turns.
    uint32_t                    EgressNextInterfaceSlot;
    // Transmit records whose result is ready for the completion function,
    // in two queues by who made the result. The hook side pushes the
    // results the adapter reported. The stack worker pushes the results of
    // frames that never reached the adapter, such as a frame whose interface
    // was gone.
    NetRing_t                   TxAdapterResults;
    NetRing_t                   TxLocalResults;
};

/**
 * Reading and writing the identity of a transmit record (see
 * NetBridgeTxRecord_t). The stack worker writes a phase with release ordering
 * and the hook side reads it with acquire ordering, so everything written
 * before the phase is visible to the hook side.
 */

static inline uint64_t
NetBridgeTxIdentityMake(
    _In_ uint32_t              generation,
    _In_ enum NetBridgeTxPhase phase)
{
    return ((uint64_t)generation << 32) | ((uint64_t)phase << NET_BRIDGE_TX_IDENTITY_PHASE_SHIFT);
}

static inline uint32_t
NetBridgeTxIdentityGetGeneration(
    _In_ uint64_t identity)
{
    return (uint32_t)(identity >> 32);
}

static inline enum NetBridgeTxPhase
NetBridgeTxIdentityGetPhase(
    _In_ uint64_t identity)
{
    return (enum NetBridgeTxPhase)((identity & NET_BRIDGE_TX_IDENTITY_PHASE_MASK) >>
                                   NET_BRIDGE_TX_IDENTITY_PHASE_SHIFT);
}

/**
 * @brief Changes the phase of a transmit record and keeps the result flag that
 * the hook side may set at the same time. The release ordering publishes
 * everything written before it. Stack worker only.
 *
 * @return The identity just before the change, so the caller can see whether
 *         a result had arrived.
 */
static inline uint64_t
NetBridgeTxSetPhase(
    _InOut_ atomic_uint_least64_t* identity,
    _In_    enum NetBridgeTxPhase  phase)
{
    uint64_t current = atomic_load_explicit(identity, memory_order_relaxed);
    uint64_t updated;

    do {
        updated = (current & ~NET_BRIDGE_TX_IDENTITY_PHASE_MASK) |
                  ((uint64_t)phase << NET_BRIDGE_TX_IDENTITY_PHASE_SHIFT);
    } while (!atomic_compare_exchange_weak_explicit(identity, &current, updated,
                                                    memory_order_release, memory_order_relaxed));
    return current;
}

// The adapter identity of a transmit record. It is written before the
// SUBMITTING phase is published, and both sides read it.
static inline uuid_t
NetBridgeTxGetDevice(
    _In_ const NetBridgeTxRecord_t* record)
{
    return (uuid_t)atomic_load_explicit(&record->Device, memory_order_relaxed);
}

static inline uint32_t
NetBridgeTxGetPort(
    _In_ const NetBridgeTxRecord_t* record)
{
    return atomic_load_explicit(&record->Port, memory_order_relaxed);
}

static inline uint64_t
NetBridgeTxGetInstance(
    _In_ const NetBridgeTxRecord_t* record)
{
    return atomic_load_explicit(&record->InstanceId, memory_order_relaxed);
}

/**
 * Functions shared by the source files of the bridge. They are internal to the
 * bridge, and nothing outside bridge/ may call them.
 */

/**
 * @brief Adds one to a counter.
 */
static inline void
NetBridgeIncrement(
    _InOut_ atomic_uint_least64_t* counter)
{
    atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
}

/**
 * @brief Marks the bridge as faulted, stops admission and logs the reason.
 * The records are kept as they are, and the bridge stays faulted from then on.
 * Called by the hook side and by the stack worker (bridge.c).
 */
void
NetBridgeFault(
    _In_ NetBridge_t* bridge,
    _In_ const char*  reason);

/**
 * @brief Pushes a record index to one of the queues of the bridge. Every queue
 * has room for every record it can carry, so a push only fails if the state of
 * the bridge is broken. The failure is logged with the name of the queue and
 * the bridge is faulted (bridge.c). Called by the hook side and by the stack
 * worker, each on the queues it produces.
 *
 * @param recordIndex The index to push: a record, or a port entry for the
 *        lifecycle queue.
 * @param queueName   Name of the queue for the log, such as "ready".
 * @return true if the index was pushed, false if the bridge is now faulted.
 */
bool
NetBridgePushRecord(
    _In_ NetBridge_t* bridge,
    _In_ NetRing_t*   queue,
    _In_ uint32_t     recordIndex,
    _In_ const char*  queueName);

/**
 * @brief Wakes the stack worker after work was published. A wake up that fails
 * is counted and the work stays published. Called by the hook side
 * (bridge.c).
 */
void
NetBridgeWakeWorker(
    _In_ NetBridge_t* bridge);

/**
 * Hooks of the adapter registry. NetBridgeGetAdapterHooks (bridge.c) puts
 * them in the hook table, with the bridge as their context. They run on the
 * hook side and follow its rules (see bridge.h).
 */

/**
 * @brief The ReceivePacket hook (rx.c). Offers a received packet.
 *
 * @return true if the bridge stored the token and must now release it. false,
 *         without touching the token, if there is no free record, the adapter
 *         instance is unknown, not running or refused after a failed return,
 *         or the bridge is stopped. The adapter counts a false as its own drop,
 *         and the bridge counts the reason.
 */
bool
NetBridgeOfferRx(
    _In_ void*                       context,
    _In_ uuid_t                      device,
    _In_ uint32_t                    port,
    _In_ uint64_t                    instance,
    _In_ const NetAdapterRxPacket_t* packet);

/**
 * @brief The State hook (ports.c). Reports a state change of an adapter
 * instance. A new instance on a known device and port replaces the old one.
 * Only the newest state of each device and port is kept, so a burst of changes
 * cannot fill a queue.
 */
void
NetBridgeOnState(
    _In_ void*                     context,
    _In_ uuid_t                    device,
    _In_ uint32_t                  port,
    _In_ uint64_t                  instance,
    _In_ const NetAdapterStatus_t* status);

/**
 * @brief The Link hook (ports.c). Reports the carrier of an instance. A report
 * of an instance that is not the current one of its device and port is counted
 * and ignored.
 */
void
NetBridgeOnLink(
    _In_ void*                             context,
    _In_ uuid_t                            device,
    _In_ uint32_t                          port,
    _In_ uint64_t                          instance,
    _In_ const struct ctt_netadapter_link* link);

/**
 * @brief The Removed hook (ports.c). Reports that the device was physically
 * removed. The stack worker then removes the logical interface and its
 * configuration. A driver replacement reports only a state.
 */
void
NetBridgeOnRemoved(
    _In_ void*    context,
    _In_ uuid_t   device,
    _In_ uint32_t port,
    _In_ uint64_t instance);

/**
 * @brief The Transmitted hook (tx-results.c). Reports the result of a
 * transmit. The cookie must be one that this bridge gave to the adapter, and
 * the result is checked against its record, including the device, port and
 * instance. Stale and repeated results are counted and ignored. A result after
 * a failed submit faults the bridge.
 */
void
NetBridgeOnTransmitted(
    _In_ void*    context,
    _In_ uuid_t   device,
    _In_ uint32_t port,
    _In_ uint64_t instance,
    _In_ uint64_t cookie,
    _In_ oserr_t  status);

/**
 * @brief Sets up the port entries of a new bridge (ports.c).
 */
void
NetBridgePortsInit(
    _In_ NetBridge_t* bridge);

/**
 * @brief Checks that the port entry of a device and port takes received
 * packets of an adapter instance: the instance is the current one, it is
 * running, and none of its buffers failed to return. Hook side only (ports.c).
 *
 * @param portIndexOut Receives the index of the port entry on success.
 * @return OS_EOK, OS_ENOENT if no port entry describes this instance as
 *         running, or OS_ENOTCONNECTED if a buffer of the instance could not be
 *         returned (see NetBridgePortRefuseInstance).
 */
oserr_t
NetBridgePortAdmitRx(
    _In_  NetBridge_t* bridge,
    _In_  uuid_t       device,
    _In_  uint32_t     port,
    _In_  uint64_t     instance,
    _Out_ uint32_t*    portIndexOut);

/**
 * @brief Counts a received buffer that the bridge now holds for a port entry.
 * A port entry with such buffers is never reused, so each buffer can find its
 * port entry again. Hook side only (ports.c).
 */
void
NetBridgePortAddRxRecord(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex);

/**
 * @brief Counts a received buffer of a port entry that went back to the
 * adapter. Stack worker only (ports.c).
 */
void
NetBridgePortRemoveRxRecord(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex);

/**
 * @brief Refuses every further received packet of an adapter instance on a
 * port entry, after a buffer of it could not be returned. A new instance on
 * the same device and port is not affected. Stack worker only (ports.c).
 */
void
NetBridgePortRefuseInstance(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex,
    _In_ uint64_t     instance);

/**
 * @brief Puts every receive record of a new bridge on the free queue. The
 * queues must exist (rx.c).
 */
void
NetBridgeRxInit(
    _In_ NetBridge_t* bridge);

/**
 * @brief Sets up the transmit records and their free list of a new bridge
 * (tx.c).
 */
void
NetBridgeTxInit(
    _In_ NetBridge_t* bridge);

/**
 * @brief Makes the cookie that the adapter hands back with the result of a
 * transmit: the generation of the use and the record index (tx.c).
 */
uint64_t
NetBridgeTxMakeCookie(
    _In_ uint32_t generation,
    _In_ uint32_t recordIndex);

/**
 * @brief Splits a cookie of NetBridgeTxMakeCookie (tx.c). The values are not
 * checked. The hook side uses this too.
 */
void
NetBridgeTxSplitCookie(
    _In_  uint64_t  cookie,
    _Out_ uint32_t* generationOut,
    _Out_ uint32_t* recordIndexOut);

/**
 * @brief Ends a transmit that has no result of the adapter. The frame is
 * released, the status is stored and the record waits in TxLocalResults for
 * delivery. Stack worker only (tx.c).
 */
void
NetBridgeTxFinishLocal(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ oserr_t      status);

/**
 * @brief Gives the adapter slot of a transmit record back without sending it,
 * and ends the transmit with status (see NetBridgeTxFinishLocal). If the
 * cancel fails, the frame is released and the record waits in the
 * NET_BRIDGE_TX_CANCEL_PENDING state with the status. The result work source
 * then calls this again after the retry delay. Stack worker only (tx.c).
 */
void
NetBridgeTxCancelAdapterSlot(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ oserr_t      status,
    _In_ uint64_t     now);

/**
 * @brief Publishes the SUBMITTING phase of a transmit record, whose adapter
 * identity and token are filled in. From here the hook side accepts a result.
 * Stack worker only (tx.c).
 *
 * @return The cookie to hand to Submit.
 */
uint64_t
NetBridgeTxBeginSubmit(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex);

/**
 * @brief Records the outcome of Submit. On success the record waits for the
 * result of the adapter, and its frame is released. On failure the adapter
 * slot is cancelled and the transmit ends with submitStatus (see
 * NetBridgeTxCancelAdapterSlot). If a result arrived although Submit failed,
 * the bridge is faulted and the record is kept. Stack worker only (tx.c).
 */
void
NetBridgeTxEndSubmit(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ oserr_t      submitStatus,
    _In_ uint64_t     now);

/**
 * @brief Gives a transmit record back after its result was delivered, unless
 * its generation is used up. Stack worker only (tx.c).
 */
void
NetBridgeTxFree(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex);

/**
 * @brief Sets up the empty egress lists of a new bridge (egress.c).
 */
void
NetBridgeEgressInit(
    _In_ NetBridge_t* bridge);

/**
 * @brief Adds a transmit record to the end of the egress list of its interface
 * and packet class. Stack worker only (egress.c).
 *
 * @param interfaceSlot The slot of the interface (NetInterfaceRef_t.Slot).
 * @param recordIndex   The index of the transmit record.
 */
void
NetBridgeEgressAppend(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     interfaceSlot,
    _In_ uint32_t     recordIndex);

/**
 * @brief Tells the egress source that an adapter slot of an interface became
 * free, so a busy adapter of that interface is tried again at once. Stack
 * worker only (egress.c).
 */
void
NetBridgeEgressSlotFreed(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     interfaceSlot);

#ifdef NET_CORE_TEST_HOOKS
/**
 * Pause hooks of the host tests (see util/testhook.h). NetBridgeLifecycleNext
 * runs NetBridgeTestAfterDequeue after it took a port entry from the queue and
 * NetBridgeTestAfterSnapshot after it read the entry (ports.c).
 * NetBridgeOfferRx runs NetBridgeTestOfferPause after it entered the receive
 * gate and before it takes a record (rx.c).
 */
extern void (*NetBridgeTestAfterDequeue)(void);
extern void (*NetBridgeTestAfterSnapshot)(void);
extern void (*NetBridgeTestOfferPause)(void);
#endif

#endif //!__NETD_BRIDGE_BRIDGE_PRIVATE_H__
