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
 *                  the adapter registry, the fault path, stopping admission,
 *                  the idle check and the statistics
 *   ports.c        the port entries: the state, carrier and removal hooks
 *                  of the adapters, how the stack worker reads them, and the
 *                  checks and counts that the receive path needs of them
 *   rx.c           received buffers: the receive hook, handing them to
 *                  the packet layer, and the return work source that gives
 *                  them back to the adapter
 *   tx.c           the transmit records and the frames that are written
 *                  into an adapter slot: admission, beginning a frame,
 *                  committing or aborting it, cancelling its adapter slot,
 *                  freeing the record, and its cookie
 *   tx-results.c   the transmit result hook, and the result work source
 *                  that delivers results, retries a failed cancel and frees a
 *                  transmit record
 *
 * The hooks run on the stack worker, or on the thread that starts the runtime
 * while no worker runs. The port entries and the records are therefore plain fields
 * in plain lists. The rules of the hook side are in bridge.h.
 */

#ifndef __NETD_BRIDGE_BRIDGE_PRIVATE_H__
#define __NETD_BRIDGE_BRIDGE_PRIVATE_H__

#include "bridge.h"
#include "../../base/util/indexlist.h"
#include "../../base/util/slot.h"
#include <stdatomic.h>

// Where a receive record is on its way from the adapter and back. The state also
// says which list of the bridge holds the record.
enum NetBridgeRxState {
    // In RxFree.
    NET_BRIDGE_RX_FREE = 0,
    // Filled, and waiting in RxReady.
    NET_BRIDGE_RX_READY,
    // Handed out by NetBridgeRxNext and in no list. One import or one drop must
    // follow, and both check for this state.
    NET_BRIDGE_RX_TAKEN,
    // A packet of the packet layer reads the buffer. In no list.
    NET_BRIDGE_RX_IMPORTED,
    // Waiting in RxDropped or RxDroppedRetry for its return to the adapter.
    NET_BRIDGE_RX_DROPPED,
    // The adapter would not take it back. In no list, kept for diagnostics and
    // never reused.
    NET_BRIDGE_RX_RETURN_FAILED
};

/**
 * @brief One received buffer that the bridge holds for an adapter. The receive hook
 * fills a free record, and the record is free again after the adapter took its
 * buffer back.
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

// Where a transmit record is on its way to the adapter and back. A result of the
// adapter is only taken in NET_BRIDGE_TX_SUBMITTED.
enum NetBridgeTxState {
    // In TxFree.
    NET_BRIDGE_TX_FREE = 0,
    // The record has an adapter slot, and its frame is being written into it
    // (NetBridgeTxBegin). A commit or an abort follows in the same work item.
    NET_BRIDGE_TX_BUILDING,
    // The adapter took the frame, and its result has not come yet.
    NET_BRIDGE_TX_SUBMITTED,
    // The adapter reported the result. The record waits in TxAdapterResults for the
    // completion function, and is freed after that function has run.
    NET_BRIDGE_TX_RESULT_READY,
    // The frame was given up, but its adapter slot could not be cancelled yet.
    // The cancel is tried again (NetBridgeTxCancelAdapterSlot). The sender was
    // already told, so nothing is reported when the cancel works.
    NET_BRIDGE_TX_CANCEL_PENDING,
    // The generation was used up. The record is never reused.
    NET_BRIDGE_TX_RETIRED
};

/**
 * @brief One frame on its way to an adapter, from NetBridgeTxBegin until its
 * result has been delivered to the completion function.
 *
 * State moves from FREE to BUILDING, SUBMITTED and RESULT_READY, and back to FREE. A
 * frame that is given up goes from BUILDING back to FREE, or to CANCEL_PENDING if
 * its adapter slot could not be cancelled. The Transmitted hook makes the step to
 * RESULT_READY (tx-results.c). tx.c makes all others.
 *
 * Submit calls no hook, so a result can only come after the commit of its frame has
 * returned. The result can be late, repeated or for another use of the record. So
 * the hook compares the generation and the adapter identity below, and looks at
 * State, before it takes one.
 */
typedef struct NetBridgeTxRecord {
    enum NetBridgeTxState   State;
    // Counts the uses of the record. It is part of the cookie of a frame, so the
    // result of an earlier use does not match.
    uint32_t                Generation;
    // The adapter instance that the slot in Token came from.
    uuid_t                  Device;
    uint32_t                Port;
    uint64_t                InstanceId;
    NetBindingRef_t         Binding;
    enum NetPacketClass     Class;
    // The sender that a data frame is counted for. Not used for a control
    // frame.
    enum NetFrameSender     Sender;
    // Where the result goes, as the caller of NetBridgeTxCommit named it. It
    // is set by the commit, before the frame goes to the adapter.
    NetBridgeTxCompletion_t Completion;
    // The status that the adapter reported (NET_BRIDGE_TX_RESULT_READY).
    oserr_t                 AdapterStatus;
    // The adapter slot of the frame.
    NetAdapterTxPacket_t    Token;
    // When a failed cancel is tried again (NET_BRIDGE_TX_CANCEL_PENDING).
    uint64_t                RetryAt;
} NetBridgeTxRecord_t;

// What a port entry is used for. This is not the state of the adapter, which is in
// PublishedState.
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
    // The worker is done with the instance of the entry. The entry is freed once
    // the interface of its device and port is removed and no received buffer of
    // the entry is held.
    NET_BRIDGE_PORT_RELEASE_WAITING
};

/**
 * @brief What the bridge knows about one device and port. The hooks store the newest
 * values here, and the lifecycle source of the stack reads them once per item. A
 * burst of reports is read as one.
 */
typedef struct NetBridgePort {
    enum NetBridgePortState        State;
    uuid_t                         Device;
    uint32_t                       Port;
    uint64_t                       InstanceId;

    // The newest values that the adapter reported.
    enum NetAdapterState           PublishedState;
    uint32_t                       PublishedMtu;
    uint32_t                       PublishedTxSlots;
    uint8_t                        PublishedMac[NET_MAC_SIZE];
    bool                           PublishedCarrier;
    // The device of the current instance was physically removed.
    bool                           PublishedRemoved;

    // A physical removal waits to be applied by the stack worker. A new instance
    // does not clear it, so the old interface is still removed first (see
    // NetBridgeFinishRemoval).
    bool                           RemovalWaits;
    // The entry is in the Lifecycle list.
    bool                           Queued;
    // Every report clears a release that waits.
    enum NetBridgePortReleaseState Release;
    // The instance whose buffer could not be returned, or zero. Only that instance
    // is refused, so a replacement driver on the same device and port starts with a
    // clean state.
    uint64_t                       ReturnFailedInstance;
    // Received buffers of this port entry that the bridge still holds. A port entry
    // with such buffers is never freed, so a buffer can always find its port entry
    // again.
    uint32_t                       LiveRecords;
} NetBridgePort_t;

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
    // creation.
    NetPacketContext_t*         Packets;
    NetInterfaceTable_t*        Interfaces;
    // Holds an enum NetBridgeState. New transmits and received buffers are refused
    // in every state but NET_BRIDGE_ADMITTING. NetworkRuntimeStop reads the state
    // through NetBridgeIsFaulted from another thread, so it is an atomic.
    atomic_int                  State;
    NetBridgeStats_t            Worker;

    NetBridgePort_t             Ports[NET_BRIDGE_MAX_PORTS];
    // The port entries with a report that the stack has not read yet, by index.
    NetIndexList_t              Lifecycle;
    NetIndexLink_t              LifecycleLinks[NET_BRIDGE_MAX_PORTS];

    // The receive records and their lists. A record is in one list at a time, or in
    // none (see NetBridgeRxState), so the lists share the links.
    NetBridgeRxRecord_t*        Rx;
    NetIndexLink_t*             RxLinks;
    NetIndexList_t              RxReady;
    // The number of records in RxReady (see NetBridgeRxHasRoom).
    uint32_t                    RxWaiting;
    NetIndexList_t              RxFree;
    // Dropped buffers that wait for their return to the adapter. RxDropped
    // holds those that were never tried. RxDroppedRetry holds those whose
    // return failed for a while, in the order of their retry times.
    NetIndexList_t              RxDropped;
    NetIndexList_t              RxDroppedRetry;

    NetBridgeTxRecord_t*        Tx;
    uint32_t*                   TxFree;
    uint32_t                    TxFreeCount;
    uint32_t                    TxInUse;
    // The arrays below have one element per interface slot, which is the slot
    // of NetInterfaceRef_t and not the index of a port entry.
    //
    // Records in use per interface slot. Those of data frames are also counted
    // per sender (enum NetFrameSender). Only tx.c changes the counts, when it
    // takes and when it frees a record.
    uint32_t                    TxDataInUse[NET_BRIDGE_MAX_INTERFACES][NET_FRAME_SENDER_END];
    uint32_t                    TxControlInUse[NET_BRIDGE_MAX_INTERFACES];
    uint32_t                    TxCancelPending;
    // The record of the frame that is being written, or
    // NET_BRIDGE_TX_NO_RECORD. One frame can be open at a time, and it is
    // committed or aborted before its work item ends.
    uint32_t                    TxOpenRecord;
    // Transmit records whose result the adapter reported and that wait for
    // the completion function, in the order of the reports. No other list uses
    // the links.
    NetIndexList_t              TxAdapterResults;
    NetIndexLink_t*             TxLinks;
};

// The value of NetBridge_t.TxOpenRecord while no frame is being written.
#define NET_BRIDGE_TX_NO_RECORD UINT32_MAX

// A retry time that is already due. A cancel that fails outside a work source
// has no clock at hand, so the result work source tries it again on its next
// run and sets a real retry time if it fails again.
#define NET_BRIDGE_RETRY_AT_ONCE 0ULL

/**
 * Functions shared by the source files of the bridge. They are internal to the
 * bridge, and nothing outside bridge/ may call them.
 */

/**
 * @brief Marks the bridge as faulted, stops admission and logs the reason.
 * The records are kept as they are, and the bridge stays faulted from then on
 * (bridge.c).
 */
void
NetBridgeFault(
    _In_ NetBridge_t* bridge,
    _In_ const char*  reason);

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
 * instance. Results that match no frame with the adapter and repeated results are
 * counted and ignored. The state of the bridge is not looked at, so results still
 * arrive after a stop or a fault.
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
 * running, and none of its buffers failed to return (ports.c).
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
 * A port entry with such buffers is never freed, so each buffer can find its
 * port entry again (ports.c).
 */
void
NetBridgePortAddRxRecord(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex);

/**
 * @brief Counts a received buffer of a port entry that went back to the
 * adapter (ports.c).
 */
void
NetBridgePortRemoveRxRecord(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex);

/**
 * @brief Refuses every further received packet of an adapter instance on a
 * port entry, after a buffer of it could not be returned. A new instance on
 * the same device and port is not affected (ports.c).
 */
void
NetBridgePortRefuseInstance(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex,
    _In_ uint64_t     instance);

/**
 * @brief Sets up the receive lists of a new bridge and puts every record in RxFree.
 * The records and their links must exist (rx.c).
 */
void
NetBridgeRxInit(
    _In_ NetBridge_t* bridge);

/**
 * @return true if every receive record is free, so the bridge holds no received
 *         buffer (rx.c).
 */
bool
NetBridgeRxIsIdle(
    _In_ NetBridge_t* bridge);

/**
 * @brief Sets up the transmit records, their free list and the list of results of a
 * new bridge (tx.c).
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
 * checked.
 */
void
NetBridgeTxSplitCookie(
    _In_  uint64_t  cookie,
    _Out_ uint32_t* generationOut,
    _Out_ uint32_t* recordIndexOut);

/**
 * @brief Gives the adapter slot of a transmit record back without sending
 * its frame, and frees the record. The sender was told that the frame ended
 * before this is called, so nothing is reported. If the cancel fails, the
 * record keeps its slot and waits in the NET_BRIDGE_TX_CANCEL_PENDING state.
 * The result work source then calls this again at retryAt (tx.c).
 *
 * @param retryAt When a failed cancel is tried again: a time, or
 *        NET_BRIDGE_RETRY_AT_ONCE.
 */
void
NetBridgeTxCancelAdapterSlot(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ uint64_t     retryAt);

/**
 * @brief Gives a transmit record back after its result was delivered, unless
 * its generation is used up (tx.c).
 */
void
NetBridgeTxFree(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex);

#endif //!__NETD_BRIDGE_BRIDGE_PRIVATE_H__
