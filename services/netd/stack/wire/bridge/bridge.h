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
 * Bridge between the adapter registry and the packet layer.
 *
 * The stack worker talks to the network drivers through the adapter registry
 * (adapters/) and runs the passes of the stack. The registry reports through
 * hooks, which run on the stack worker too. The bridge hands work between the
 * two through lists of record indices: received buffers and
 * transmit results go to the stack, and returned buffers go to the adapters. A
 * frame to send is written straight into a transmit slot of its adapter (see
 * NetBridgeTxBegin), so no frame waits in the bridge.
 *
 * Rules of the hook side. The hook side is the code that runs inside the hooks
 * that NetBridgeGetAdapterHooks fills in. It runs on the stack worker, or on the
 * thread that starts the runtime while no worker runs, so a hook never runs at the
 * same time as another function of the bridge. A hook only stores its report in
 * preallocated records and lists. It never parses a packet, never allocates, never
 * takes a lock of the stack and never calls back into the registry, which is in the
 * middle of a step of a session. The work sources of the stack take the reports
 * later. A hook wakes nobody, since the worker looks for this work before it sleeps.
 *
 * Every other function is for the stack worker only. The bridge runs its own
 * work through the work sources it fills in. docs/threading.md lists every
 * caller of the hooks.
 *
 * A port entry is what the bridge keeps for one device and port of the
 * registry. It is not a binding (NetBindingRef_t), which is one attachment of
 * an adapter instance to a logical interface and is what a transmit names.
 */

#ifndef __NETD_BRIDGE_BRIDGE_H__
#define __NETD_BRIDGE_BRIDGE_H__

#include "../../../adapters/registry/registry.h"
#include "../../routing/tables/interface.h"
#include "../../base/packet/frame.h"
#include "../../base/packet/packet.h"
#include "../../base/util/nettime.h"
#include "../../base/util/scheduler.h"

// The most device and port pairs the bridge can track at the same time.
#define NET_BRIDGE_MAX_PORTS 16

// The most interface slots (NetInterfaceRef_t.Slot) the bridge keeps transmit
// state for. Each interface has one device and port, so this equals
// NET_BRIDGE_MAX_PORTS. The interface table of the stack must not have more
// slots than this.
#define NET_BRIDGE_MAX_INTERFACES 16

_Static_assert(NET_BRIDGE_MAX_INTERFACES == NET_BRIDGE_MAX_PORTS,
               "each interface of the bridge has exactly one port entry");

/**
 * @brief The registry operations the bridge uses, as a table so tests can
 * replace the registry with a model. Each operation is the
 * NetworkAdapterRegistry* function of the same name. Every operation names the
 * adapter instance that the work belongs to, and the registry reports OS_ENOENT
 * if that instance is no longer the one behind the device and port. The stack
 * worker calls them, never the hook side.
 *
 * TxSubmit must return before the Transmitted hook is called for its frame. The
 * bridge takes a result only for a frame whose submit has returned. A result that
 * comes earlier is counted as stale (TxHooksStale), and the frame then never gets
 * its completion.
 */
typedef struct NetBridgeBackend {
    void*    Context;
    oserr_t  (*RxRelease)(void* context, uuid_t device, uint32_t port, uint64_t instance,
                          NetAdapterRxPacket_t* packet);
    oserr_t  (*TxAcquire)(void* context, uuid_t device, uint32_t port, uint64_t instance,
                          NetAdapterTxPacket_t* packet);
    oserr_t  (*TxSubmit)(void* context, uuid_t device, uint32_t port, uint64_t instance,
                         NetAdapterTxPacket_t* packet, uint32_t length, uint64_t cookie);
    oserr_t  (*TxCancel)(void* context, uuid_t device, uint32_t port, uint64_t instance,
                         NetAdapterTxPacket_t* packet);
} NetBridgeBackend_t;

/**
 * @brief Called by the worker once for every frame that NetBridgeTxCommit
 * accepted, with the cookie of the caller and the final status. Status is OS_EOK if the device finished reading the frame, which
 * does not mean the peer got it.
 */
typedef void (*NetBridgeTxResultFunction_t)(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status);

/**
 * @brief Where the result of one transmit goes. Each sender names its own
 * completion function when it commits a frame, so the bridge never has to
 * tell the senders apart.
 */
typedef struct NetBridgeTxCompletion {
    // The completion function, with Context as its context. Required.
    NetBridgeTxResultFunction_t Function;
    void*                       Context;
    // Value handed back to Function. The bridge does not read it.
    uint64_t                    Cookie;
} NetBridgeTxCompletion_t;

/**
 * @brief Limits of a bridge and its backend.
 *
 * RxRecords and TxRecords are the numbers of records. RxRecords must be at least
 * one, and TxRecords must be above TxControlReserve. MaxPorts is at most
 * NET_BRIDGE_MAX_PORTS. TxPerInterface is the most records that data frames of
 * one interface can hold at the same time. It must be at least
 * NET_FRAME_SENDER_COUNT, since every sender has a place kept for it (see
 * NetBridgeTxBegin). TxControlReserve is the number of records that data frames
 * never take, and also the most records the control frames of one interface can
 * hold. A frame that cannot be admitted gets
 * OS_EBUSY. RetryNanoseconds is the delay before a failed cancel of an adapter
 * slot or a temporary release failure is tried again. See docs/packet-core-design.md for how to
 * size these values.
 */
typedef struct NetBridgeConfig {
    uint32_t           RxRecords;
    uint32_t           TxRecords;
    uint32_t           TxPerInterface;
    uint32_t           TxControlReserve;
    uint32_t           MaxPorts;
    uint64_t           RetryNanoseconds;
    NetBridgeBackend_t Backend;
} NetBridgeConfig_t;

/**
 * @brief Counters. The first group is updated by the hooks and the second by the
 * other functions. Only the stack worker may read them while it runs.
 */
typedef struct NetBridgeStats {
    uint64_t RxOffered;
    uint64_t RxAccepted;
    uint64_t RxRefusedFull;
    uint64_t RxRefusedStopped;
    uint64_t RxRefusedNoPort;
    // Results that match no frame with the adapter, and results that were reported
    // again before the first one was delivered.
    uint64_t TxHooksStale;
    uint64_t TxHooksDuplicate;
    uint64_t LifecycleDropped;

    uint64_t RxReturned;
    uint64_t RxReturnRetries;
    uint64_t RxReturnFailures;
    // Frames that were committed, and results that were delivered.
    uint64_t TxAccepted;
    uint64_t TxResults;
    // Frames that could not begin, because the adapter had no free slot.
    uint64_t TxBusy;
    // Frames that were begun and then given up: aborted by the sender, or
    // ended by a commit that failed.
    uint64_t TxAborted;
    // Frames that a sender left open, found and aborted by the next
    // NetBridgeTxBegin. Each one is a bug of that sender.
    uint64_t TxBuildLeaks;
    uint64_t TxCancelFailures;
} NetBridgeStats_t;

typedef struct NetBridge NetBridge_t;

/**
 * @brief Allocates a bridge with all its records.
 *
 * @param packets    The packet context that received buffers are imported
 *                   into. It must outlive the bridge.
 * @param interfaces The interface table that a binding is checked against
 *                   when a frame begins. It must outlive the bridge.
 * @return OS_EOK, OS_EINVALPARAMS for a bad configuration or a missing packet
 *         context or interface table, or OS_EOOM. The rule that rejected a
 *         configuration is logged.
 */
__EXTERN oserr_t
NetBridgeCreate(
    _In_  const NetBridgeConfig_t* config,
    _In_  NetPacketContext_t*      packets,
    _In_  NetInterfaceTable_t*     interfaces,
    _Out_ NetBridge_t**            bridgeOut);

/**
 * @brief Frees a bridge. It refuses while any record is still in use, because
 * the adapter would otherwise keep a buffer or a hook target that is gone.
 * Stop admission and drain first, and detach the hooks before destroying.
 *
 * @return OS_EOK or OS_EBUSY. The bridge is unchanged on failure.
 */
__EXTERN oserr_t
NetBridgeDestroy(
    _In_ NetBridge_t* bridge);

/**
 * @brief Fills in the hooks of the bridge for the adapter registry (see
 * NetworkAdapterRegistrySetHooks), with the bridge as their context. The hooks
 * follow the rules of the hook side at the top of this file. What each hook
 * does is described on its declaration in bridge-private.h. A frame that
 * ReceivePacket declines is dropped and counted by the adapter.
 */
__EXTERN void
NetBridgeGetAdapterHooks(
    _In_  NetBridge_t*                   bridge,
    _Out_ NetworkAdapterRegistryHooks_t* hooksOut);

/**
 * Worker interface.
 */

/**
 * @brief The latest reported state of one device and port, read by the
 * worker from the port entry of the bridge.
 */
typedef struct NetBridgeLifecycleEvent {
    // Index of the port entry in the bridge, for NetBridgeReleasePort.
    uint32_t             PortIndex;
    uuid_t               Device;
    uint32_t             Port;
    uint64_t             InstanceId;
    enum NetAdapterState State;
    uint32_t             Mtu;
    // The number of transmit slots of the adapter, or zero while it is not
    // known. See NetAdapterStatus_t.
    uint32_t             TxSlots;
    uint8_t              Mac[NET_MAC_SIZE];
    bool                 CarrierUp;
    // The device of this instance was physically removed.
    bool                 Removed;
    // A physical removal of the device and port was not applied yet. The interface
    // must be removed before the state above is applied, which can already be the
    // state of an instance that was discovered after the removal. It is set in every
    // event until NetBridgeFinishRemoval is called.
    bool                 RemovalWaits;
} NetBridgeLifecycleEvent_t;

/**
 * @return true if an adapter state means the instance is gone and reports
 *         nothing more: closing, closed, failed or quarantined.
 */
static inline bool
NetBridgeIsTerminalState(
    _In_ enum NetAdapterState state)
{
    return state == NET_ADAPTER_CLOSING || state == NET_ADAPTER_CLOSED ||
           state == NET_ADAPTER_FAILED || state == NET_ADAPTER_QUARANTINED;
}

/**
 * @brief Takes the lifecycle event of the next port entry that changed.
 * Because a port entry is queued at most once, this always shows the newest
 * state. If the instance differs from the one the worker knew, the old
 * instance is gone.
 *
 * @return OS_EOK or OS_ENOENT if nothing changed.
 */
__EXTERN oserr_t
NetBridgeLifecycleNext(
    _In_  NetBridge_t*               bridge,
    _Out_ NetBridgeLifecycleEvent_t* lifecycleOut);

/**
 * @return true if a port entry changed and NetBridgeLifecycleNext would give its
 *         event.
 */
__EXTERN bool
NetBridgeLifecycleHasWork(
    _In_ NetBridge_t* bridge);

/**
 * @brief Tells the bridge that the physical removal of an event was applied. The
 * worker calls it after it has removed the interface, or found that there is none.
 * If removing the interface failed, the worker does not call it. The next event of
 * the port entry then asks for the removal again.
 *
 * @param event The event that NetBridgeLifecycleNext gave out last, with
 *        RemovalWaits set.
 */
__EXTERN void
NetBridgeFinishRemoval(
    _In_ NetBridge_t*                     bridge,
    _In_ const NetBridgeLifecycleEvent_t* event);

/**
 * @brief Asks the bridge to give a port entry in a terminal state back for
 * reuse. The worker calls it once it has applied the terminal event, and the
 * bridge does the rest.
 *
 * The entry is freed when two things hold. The interface table has no
 * interface for the device and port of the entry, since a later physical
 * removal must still reach the entry of an interface that exists. And every
 * received buffer of the entry has returned. If one of them does not hold
 * yet, the bridge keeps the request and finishes it in
 * NetBridgeReleaseDrainedPorts.
 *
 * A new report of the port entry drops a request that waits. If the new state is
 * terminal too, the worker asks again when it applies it.
 *
 * @param event The terminal lifecycle event that the worker processed.
 * @return OS_EOK if the port entry was freed, OS_EBUSY if the request waits for the
 *         interface or for buffers, OS_ENOENT if the entry no longer shows the event
 *         or has a newer report, in which case nothing is kept and the newer report
 *         is processed as its own event, or OS_EINVALPARAMS if the event names no
 *         port entry or no terminal state.
 */
__EXTERN oserr_t
NetBridgeReleasePort(
    _In_ NetBridge_t*                     bridge,
    _In_ const NetBridgeLifecycleEvent_t* event);

/**
 * @brief Finishes the releases that wait and can go ahead now (see
 * NetBridgeReleasePort). The worker calls it after every pass, since a pass
 * can remove an interface or return the last buffer of an instance.
 */
__EXTERN void
NetBridgeReleaseDrainedPorts(
    _In_ NetBridge_t* bridge);

/**
 * @brief A received packet taken from the list of waiting frames. Index identifies
 * the record, and must be given back exactly once: to one NetBridgeRxImport
 * that succeeds, or to one NetBridgeRxDrop. The bridge checks this. A record
 * that is given back a second time is left alone, and the bridge is faulted
 * (see NetBridgeIsFaulted). Data and Length stay valid until the release.
 */
typedef struct NetBridgeRx {
    uint32_t               Index;
    uuid_t                 Device;
    uint32_t               Port;
    uint64_t               InstanceId;
    const void*            Data;
    uint32_t               Length;
    // Checksum result the adapter reported for the frame, see
    // NetAdapterRxChecksum_t. Zero flags when it reported nothing.
    NetAdapterRxChecksum_t Checksum;
} NetBridgeRx_t;

__EXTERN bool
NetBridgeRxHasWork(
    _In_ NetBridge_t* bridge);

/**
 * @brief Tells if the list of received frames that wait for the worker has room for
 * count more. The runtime asks this before it reads a driver message, which can
 * report many frames at once. Frames that a protocol holds do not count, since
 * they are no longer in the list. Nothing is changed.
 *
 * @param count Number of frames. The answer is always false for more than
 *        NetBridgeConfig_t.RxRecords.
 * @return true if count more frames fit.
 */
__EXTERN bool
NetBridgeRxHasRoom(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     count);

/**
 * @brief Takes the next received packet.
 *
 * @return OS_EOK or OS_ENOENT if none is waiting.
 */
__EXTERN oserr_t
NetBridgeRxNext(
    _In_  NetBridge_t*   bridge,
    _Out_ NetBridgeRx_t* rxOut);

/**
 * @brief Makes a sealed packet of the bytes without copying. When the last
 * view of the packet is released, the core queues the buffer for return and
 * the return source (see NetBridgeGetReturnSource) gives it back to the
 * adapter.
 *
 * @return OS_EOK, or the error of NetPacketImport, in which case the record is
 *         unchanged and the caller drops it. OS_EINVALPARAMS is also returned
 *         for a record that was imported or dropped before. Nothing is
 *         imported then, and the bridge is faulted.
 */
__EXTERN oserr_t
NetBridgeRxImport(
    _In_  NetBridge_t*         bridge,
    _In_  const NetBridgeRx_t* rx,
    _Out_ NetPacketRef_t*      packetOut);

/**
 * @brief Drops a received packet that was not imported. The buffer is queued
 * for return to the adapter. A record that was imported or dropped before is
 * not queued a second time, and the bridge is faulted.
 */
__EXTERN void
NetBridgeRxDrop(
    _In_ NetBridge_t*         bridge,
    _In_ const NetBridgeRx_t* rx);

/**
 * @brief Fills in the work source that gives received buffers back to the
 * adapter, with the bridge as its context (see util/scheduler.h). One item is
 * one return: a dropped packet, or an imported buffer whose last view is gone.
 * Success frees the record for new packets. A temporary error schedules a
 * retry after the configured delay, which is the deadline of the source. Any
 * other error, including OS_ENOENT for an unknown token, keeps the record and
 * stops admission for that adapter instance, because the adapter may still use
 * the buffer. The quota and DeadlineEndsPass are left for the caller to set.
 */
__EXTERN void
NetBridgeGetReturnSource(
    _In_  NetBridge_t*          bridge,
    _Out_ NetSchedulerSource_t* sourceOut);

/**
 * @brief Begins a frame on a binding. This takes a transmit record and a
 * free transmit slot of the adapter, and starts an empty frame in that slot.
 * The sender writes the frame through the functions of packet/frame.h and
 * then calls NetBridgeTxCommit or NetBridgeTxAbort.
 *
 * A frame is open only inside one work item: the function that begins it
 * commits or aborts it before it returns to the scheduler. Nothing waits with
 * an adapter slot. One frame can be open at a time. If a frame is still open
 * when this is called, its sender left it behind. That frame is aborted,
 * logged and counted in TxBuildLeaks, and the call goes on.
 *
 * Data frames share the places of their interface (TxPerInterface). For each
 * sender that has no data frame on the interface one place is kept free, and
 * no other sender gets it. A sender that finds no place therefore holds one
 * already. That place is free again when its record is: after the result was
 * delivered, or after the adapter slot of a frame that was given up was
 * cancelled. A cancel that is tried again keeps the place, and its end is
 * reported to nobody.
 *
 * A sender that holds no place can still get OS_EBUSY, because the adapter is
 * full or because the frames of other interfaces hold all records. TxRecords
 * must be large enough to avoid the second case.
 *
 * The frame may hold as many bytes as the adapter slot has room for, but no
 * more than the MTU of the interface plus the Ethernet header. An append that
 * passes that limit fails with OS_EBUFFER.
 *
 * @param binding     Adapter binding to send on. It is checked against the
 *                    interface table here.
 * @param packetClass Admission class of the frame.
 * @param sender      The protocol that a data frame is counted for. It is not
 *                    read for a control frame.
 * @param frameOut    Receives the empty frame. It is closed on failure.
 * @return OS_EOK, OS_EBUSY if the interface has no place left for the sender,
 *         only the control reserve is left or the adapter has no free slot,
 *         OS_ENOENT if the interface is gone or the binding was detached or
 *         replaced, OS_ENOTCONNECTED if the bridge is stopped or faulted or
 *         the interface cannot send now, OS_EINVALPARAMS for a bad binding or
 *         class or a data frame without a sender, or another error of the
 *         adapter. Nothing is held on failure.
 */
__EXTERN oserr_t
NetBridgeTxBegin(
    _In_  NetBridge_t*           bridge,
    _In_  const NetBindingRef_t* binding,
    _In_  enum NetPacketClass    packetClass,
    _In_  enum NetFrameSender    sender,
    _Out_ NetFrame_t*            frameOut);

/**
 * @brief Hands the written frame to the adapter. The bytes that were written
 * are sent, and the checksum request of the frame goes to the adapter with
 * them. The frame object is closed whatever the result is.
 *
 * On success the completion function is called exactly once later, with the
 * result of the adapter. On failure the frame has ended here: its adapter slot
 * is given back, the completion function is never called, and the sender has
 * nothing to abort.
 *
 * @param frame      The frame from NetBridgeTxBegin.
 * @param completion Where the result of the transmit goes. It is copied.
 * @return OS_EOK, OS_ENOENT if the frame is not the one the bridge has open,
 *         OS_EINVALPARAMS for a frame shorter than the Ethernet header or a
 *         completion without a function, OS_ENOTCONNECTED if the bridge was
 *         stopped or faulted meanwhile, or the error of the adapter. The adapter reports
 *         OS_ENOENT if the instance was replaced and OS_ENOTCONNECTED if it
 *         cannot send now.
 */
__EXTERN oserr_t
NetBridgeTxCommit(
    _In_    NetBridge_t*                   bridge,
    _InOut_ NetFrame_t*                    frame,
    _In_    const NetBridgeTxCompletion_t* completion);

/**
 * @brief Gives up a frame from NetBridgeTxBegin. Its adapter slot is given
 * back and nothing is reported later. The frame object is closed.
 *
 * @return OS_EOK, or OS_ENOENT if the frame is not the one the bridge has
 *         open, in which case nothing changed.
 */
__EXTERN oserr_t
NetBridgeTxAbort(
    _In_    NetBridge_t* bridge,
    _InOut_ NetFrame_t*  frame);

/**
 * @brief Fills in the work source that delivers transmit results, with the
 * bridge as its context (see util/scheduler.h). One item delivers one result to
 * the completion function, or retries one cancellation that failed earlier. A
 * record is freed only after its result has been delivered or its adapter slot
 * was given back. The deadline of the source is the earliest retry time, or zero
 * while a result waits. The quota and DeadlineEndsPass are left for the caller to
 * set.
 */
__EXTERN void
NetBridgeGetTxResultSource(
    _In_  NetBridge_t*          bridge,
    _Out_ NetSchedulerSource_t* sourceOut);

/**
 * @brief Stops accepting new received packets and new transmits. Hooks
 * stay active, so results of work in flight are still delivered. A faulted
 * bridge stays faulted.
 */
__EXTERN void
NetBridgeStopAdmission(
    _In_ NetBridge_t* bridge);

/**
 * @return true if the bridge holds no record: no receive buffer, no transmit
 *         and no pending cancellation. Only then can it be destroyed.
 */
__EXTERN bool
NetBridgeIsIdle(
    _In_ NetBridge_t* bridge);

/**
 * @return true if an inconsistency was found, such as a received packet that was
 *         given back twice. A faulted bridge stops admission and its records are
 *         kept. A fault is never cleared.
 */
__EXTERN bool
NetBridgeIsFaulted(
    _In_ NetBridge_t* bridge);

__EXTERN void
NetBridgeGetStats(
    _In_  NetBridge_t*      bridge,
    _Out_ NetBridgeStats_t* statsOut);

#endif //!__NETD_BRIDGE_BRIDGE_H__
