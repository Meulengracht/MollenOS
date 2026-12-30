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
 */

#ifndef __ETHERNET_NETADAPTER_PRIVATE_H__
#define __ETHERNET_NETADAPTER_PRIVATE_H__

#include <ddk/eth/netadapter.h>
#include <ddk/dma/dma.h>
#include <ds/list.h>
#include <os/shm.h>
#include <os/handle.h>
#include <ctt_netadapter_service_server.h>

DECL_STRUCT(EthernetPool);

// Fixed common-layer capacities, independent of MAC registration requirements.
// ETHERNET_SLOTS, the most packet slots in one pool, is in netadapter.h.
// Index of a direction in the tables of a session.
#define ETHERNET_TX 0
#define ETHERNET_RX 1
// A session has one pool for each direction.
#define ETHERNET_POOLS 2
// Maximum number of packets accepted in one submit request.
#define ETHERNET_BATCH 16
// Number of recent submit results kept so a client can safely retry a request.
#define ETHERNET_WINDOW 4
// Number of completion records kept until the client acknowledges them.
// Admission counts outstanding packets against this limit before queueing them.
// Room for a full RX pool and a full TX pool of outstanding packets, plus as
// many unacknowledged results again.
#define ETHERNET_JOURNAL 512
// Maximum shared-memory capacity accepted for one packet pool. Holds a full
// pool of 2048-byte slots, which is what a client gets when it keeps each
// slot within one 4 KiB page.
#define ETHERNET_POOL_BYTES (ETHERNET_SLOTS * 2048)

/**
 * @brief Whether the MAC's device can reach a slot, and whether it may be
 * accessing the slot now.
 */
enum EthernetSlotDma {
    // The slot has no device mapping. The MAC copies its frames.
    ETHERNET_SLOT_DMA_NONE,
    // The slot is mapped and the card has no access to it.
    ETHERNET_SLOT_DMA_IDLE,
    // A range of the slot is given to the card (EthernetPacketBeginDma).
    ETHERNET_SLOT_DMA_OPEN
};

// Largest headroom, tailroom or frame alignment a MAC may register. Keeps a
// full-size frame and its room within a 2048-byte slot.
#define ETHERNET_ROOM_MAX 256
// Optional contract features the common code knows how to negotiate. The MAC
// decides which of them it offers.
#define ETHERNET_OPTIONAL_FEATURES \
    (CTT_NETADAPTER_FEATURE_TX_CHECKSUM | CTT_NETADAPTER_FEATURE_RX_CHECKSUM)
// Initial allocation for closed sessions remembered for retry handling.
#define ETHERNET_INITIAL_CLOSED_SESSIONS 16

/**
 * @brief Packet description, sequence and completion state for one pool slot.
 */
struct EthernetSlot {
    // Pool containing this slot. Valid while the pool is attached.
    EthernetPool_t*              Pool;
    // Most recently accepted packet description for this slot.
    struct ctt_netadapter_packet Packet;
    // Last used submission sequence, including rejected requests.
    uint64_t                     Sequence;
    // True while a queued packet still needs a completion.
    bool                         Owned;
    // Device mapping of the whole slot, or NULL.
    struct DMAMapping*           Mapping;
    // Device address of the first slot byte. Valid while Mapping is set.
    uint64_t                     DmaAddress;
    // Whether the slot is mapped, and whether the card holds a range of it.
    enum EthernetSlotDma         DmaState;
    // First byte and length of the open range, counted from the slot start.
    uint32_t                     DmaOffset;
    uint32_t                     DmaLength;
};

/**
 * @brief Shared memory of a client that serves as the packet slots of one direction.
 */
struct EthernetPool {
    // Attached client shared memory.
    OSHandle_t                 Memory;
    // CPU physical ranges used to reject overlapping pools, not to build descriptors.
    SHMSGTable_t               AliasGeometry;
    // Direction of every packet in the pool.
    enum ctt_netadapter_direction Direction;
    // Buffer and layout that the client supplied with open.
    struct ctt_netadapter_pool Description;
    // First selected byte relative to the imported token range.
    size_t                     BufferOffset;
    // Whether Memory is mapped and ready for packet copies.
    bool                       Mapped;
    // Per-slot sequence and in-flight packet state.
    EthernetSlot_t             Slots[ETHERNET_SLOTS];
};

/**
 * @brief Saved submit request and admission results used to answer retries.
 */
typedef struct EthernetBatch {
    // Client-provided identifier for this request.
    uint64_t                        Id;
    // Direction shared by all packets in the request.
    enum ctt_netadapter_direction   Direction;
    // Number of packet entries saved below.
    uint32_t                        Count;
    // Original entries used to validate retries.
    struct ctt_netadapter_packet    Packets[ETHERNET_BATCH];
    // Saved per-packet results returned on retry.
    struct ctt_netadapter_admission Admissions[ETHERNET_BATCH];
} EthernetBatch_t;

/**
 * @brief Selected completion records and final status for one drain request.
 * Sending these records does not acknowledge or remove them from the journal.
 */
typedef struct EthernetDrain {
    oserr_t                         Status;
    uint64_t                        Highest;
    uint32_t                        Count;
    struct ctt_netadapter_completion Records[ETHERNET_BATCH];
} EthernetDrain_t;

/**
 * @brief Where the session of an adapter is. A session runs once, so an open
 * follows every close.
 */
enum EthernetState {
    // No client has a session. This is zero, so cleared state is closed.
    ETHERNET_CLOSED = 0,
    // An open is setting up the pools and the queues. The state only outlives the
    // open when it failed and could not release all of it. The next open or the
    // cleanup tries that again. No client has a session here.
    ETHERNET_OPENING,
    // Queues are ready. Receive buffers may be submitted before start.
    ETHERNET_PREPARED,
    // Device is active and may process transmit and receive packets.
    ETHERNET_RUNNING,
    // The client asked to close. New work is refused, and the session stays until
    // the device is stopped and the pools are released.
    ETHERNET_STOPPING
};

/**
 * @brief What a client asks for with open.
 */
struct EthernetOpenRequest {
    // Optional features, as CTT_NETADAPTER_FEATURE bits.
    uint64_t                          Features;
    // Ethernet payload size in bytes.
    uint32_t                          Mtu;
    // Receive filter, as CTT_NETADAPTER_RX_FILTER bits.
    uint32_t                          Filter;
    // One pool for each direction, indexed by ETHERNET_TX and ETHERNET_RX.
    const struct ctt_netadapter_pool* Pools[ETHERNET_POOLS];
};

/**
 * @brief Client session, packet pools, and saved request and completion results.
 */
typedef struct EthernetSession {
    // Connection that opened the session.
    gracht_conn_t                    Owner;
    // Kernel identity checked independently of the reply endpoint.
    uint64_t                         Principal;
    // Token clients must present to identify this session.
    struct ctt_netadapter_session    Identity;
    // Current session state.
    enum EthernetState               State;
    // First device error of the session, or OS_EOK. New packets are refused
    // after an error. drain_end reports it until the session closes.
    oserr_t                          Fault;
    // Optional features enabled at open, as CTT_NETADAPTER_FEATURE bits.
    uint64_t                         Features;
    // Identifier for the current completion-drain request.
    uint64_t                         DrainId;
    // Accepted packets awaiting results, by direction.
    uint32_t                         Outstanding[2];
    // Accepted, completed, and acknowledged sequence positions.
    struct ctt_netadapter_progress   Progress;
    // Packet, byte, error, and queue-full totals.
    struct ctt_netadapter_counters   Counters;
    // Shared memory and packet slots, by direction.
    EthernetPool_t                   Pools[ETHERNET_POOLS];
    // Recent requests and their saved admission results.
    EthernetBatch_t                  Batches[ETHERNET_WINDOW];
    // Results kept until the client acknowledges them.
    struct ctt_netadapter_completion Journal[ETHERNET_JOURNAL];
} EthernetSession_t;

/**
 * @brief Session identity and client credentials used to answer repeated closes.
 */
typedef struct EthernetClosedSession {
    // Identity of the session that was closed.
    struct ctt_netadapter_session Identity;
    // Connection that opened that session.
    gracht_conn_t                 Owner;
    // Kernel principal of the client that opened the session.
    uint64_t                      Principal;
} EthernetClosedSession_t;

/**
 * @brief Protocol state allocated at registration and released by EthernetCleanup.
 * Registry access and changes to this state require the adapter lock.
 */
struct EthernetAdapterState {
    element_t                        Header;
    uuid_t                           DeviceId;
    bool                             Registered;
    // Also set when Prepare failed and Stop is still required for cleanup.
    bool                             QueuesPrepared;
    struct ctt_netadapter_info       Info;
    // MAC requirements copied at registration.
    struct EthernetRegistrationConfig Config;
    struct ctt_netadapter_link       Link;
    EthernetSession_t                Session;
    EthernetClosedSession_t*         Closed;
    size_t                           ClosedCount;
    size_t                           ClosedCapacity;
};

/**
 * @brief Get the module endpoint identity used as the session generation.
 * @return Native server handle. The module server must already be open.
 */
__EXTERN uint64_t
EthernetGeneration(void);

/**
 * @brief Authenticate a session against kernel credentials and its reply endpoint.
 * The caller must hold the adapter lock.
 *
 * @param message Request with kernel-supplied credentials.
 * @param identity Client session token.
 * @return Adapter with the matching open session, or NULL on mismatch.
 */
__EXTERN EthernetDevice_t*
EthernetFindSession(
    _In_ const struct gracht_message*         message,
    _In_ const struct ctt_netadapter_session* identity);

/**
 * @brief Authenticate a repeated close without changing a newer session.
 * The caller must hold the adapter lock.
 *
 * @param message Request with kernel-supplied credentials.
 * @param identity Client session token.
 * @return true if the session and client credentials match a saved close.
 */
__EXTERN bool
EthernetWasClosed(
    _In_ const struct gracht_message*         message,
    _In_ const struct ctt_netadapter_session* identity);

/**
 * @brief Prepare the MAC queues of a session that opens. Errors require a stop
 * before the pools can go.
 * @param device Adapter protected by the adapter lock.
 * @return MAC prepare status. QueuesPrepared stays set even on failure.
 */
__EXTERN oserr_t
EthernetQueuesPrepare(
    _InOut_ EthernetDevice_t* device);

/**
 * @brief Submit a slot with space reserved for its completion.
 * @param device Adapter protected by the adapter lock.
 * @param slot Accepted slot with reserved completion space.
 * @return OS_EOK if queued, OS_EINPROGRESS if device access is uncertain and
 *         stop is required, or an error confirming that the packet was not queued.
 */
__EXTERN oserr_t
EthernetQueuePacket(
    _In_ EthernetDevice_t* device,
    _In_ EthernetSlot_t*   slot);

/**
 * @brief Tell the MAC that the last packet of a client batch has been
 * submitted. Does nothing for a MAC without the BatchEnd callback.
 * @param device Adapter protected by the adapter lock.
 */
__EXTERN void
EthernetQueueBatchEnd(
    _In_ EthernetDevice_t* device);

/**
 * @brief Send a fault notification after the session has been marked faulted.
 * @param device Open session protected by the adapter lock.
 * @param status Failure to report. A send failure leaves session state unchanged.
 */
__EXTERN void
EthernetSendFault(
    _In_ EthernetDevice_t* device,
    _In_ oserr_t           status);

/**
 * @brief Send the saved link snapshot without changing its sequence. A lost event
 * is repaired by the next drain, as drain_end carries the snapshot too.
 * @param device Open session protected by the adapter lock.
 */
__EXTERN void
EthernetSendLink(
    _In_ EthernetDevice_t* device);

/**
 * @brief Attach a client's shared memory as the packet pool of one direction.
 *
 * Checks the layout, maps the memory for the CPU and maps every slot for the
 * MAC's device. The memory must not overlap the pool of the other direction,
 * including memory attached through a different handle.
 *
 * On failure the pool stays unavailable. What could not be released again stays
 * in it, and EthernetPoolsDetach tries that again.
 *
 * @param device Device with the session that opens. Its pool must be empty.
 * @param index ETHERNET_TX or ETHERNET_RX.
 * @param description Buffer and memory layout of the pool.
 * @return OS_EOK on success, or an error if the pool cannot be used.
 */
__EXTERN oserr_t
EthernetPoolAttach(
    _InOut_ EthernetDevice_t*                 device,
    _In_    unsigned int                      index,
    _In_    const struct ctt_netadapter_pool* description);

/**
 * @brief Check whether a description names the buffer and the layout of a pool
 * that is attached. Tells a repeated open from one that asks for other pools.
 *
 * @param device Device with an open session.
 * @param index ETHERNET_TX or ETHERNET_RX.
 * @param description Buffer and memory layout to compare.
 * @return true if every field is the same.
 */
__EXTERN bool
EthernetPoolMatches(
    _In_ const EthernetDevice_t*           device,
    _In_ unsigned int                      index,
    _In_ const struct ctt_netadapter_pool* description);

/**
 * @brief Detach both pools after the device has stopped using their memory.
 *
 * Requires a successful queue reset, unless the queues were never prepared.
 * Releases attached SHM handles, including those of a pool whose attach failed.
 * If a release fails, the remaining resources stay available for another attempt.
 *
 * @param device Device whose session pools are being detached.
 * @return OS_EOK after both pools are released, otherwise a cleanup error.
 */
__EXTERN oserr_t
EthernetPoolsDetach(
    _InOut_ EthernetDevice_t* device);

/**
 * @brief Send saved completion records newer than the client's known sequence.
 *
 * Records stay saved after sending, including when delivery fails. They are
 * removed only after a valid cumulative acknowledgement.
 *
 * @param device Device whose session contains the records.
 * @param after Sequence saved before polling or resetting queues. Must not
 *              precede the retired completion sequence.
 */
__EXTERN void
EthernetPushCompletions(
    _In_ EthernetDevice_t* device,
    _In_ uint64_t          after);

/**
 * @brief Copy saved completion records after an unretired sequence.
 *
 * The caller must hold the adapter lock. Selection does not acknowledge records
 * or send events. The same selection is used for unsolicited pushes and drains.
 *
 * @param device Session containing the journal.
 * @param after Exclusive sequence boundary, between retired and highest progress.
 * @param limit Maximum records to copy, from one through ETHERNET_BATCH.
 * @param records Output storage for at least limit records.
 * @param countOut Number copied, or zero on error.
 * @return OS_EOK, OS_ENOENT for a retired boundary, or OS_EINVALPARAMS.
 */
__EXTERN oserr_t
EthernetReadCompletions(
    _In_  const EthernetDevice_t*           device,
    _In_  uint64_t                          after,
    _In_  uint32_t                          limit,
    _Out_ struct ctt_netadapter_completion* records,
    _Out_ uint32_t*                         countOut);

/**
 * @brief Poll, acknowledge progress and select records for a new drain request.
 *
 * The caller must hold the adapter lock. Polling may push new completions; the
 * caller sends the selected records and drain result after this operation.
 *
 * @param device Authenticated session receiving the drain request.
 * @param request Increasing request identifier. Older IDs are ignored.
 * @param after Exclusive completion sequence boundary.
 * @param limit Maximum number of completion records requested.
 * @param ack Cumulative progress applied before selecting records.
 * @param result Selection and status for the reply. Untouched for ignored IDs.
 * @return true if the request needs a reply, false if its ID was ignored.
 */
__EXTERN bool
EthernetDrain(
    _InOut_ EthernetDevice_t*               device,
    _In_    uint64_t                        request,
    _In_    uint64_t                        after,
    _In_    uint32_t                        limit,
    _In_    const struct ctt_netadapter_ack* ack,
    _Out_   EthernetDrain_t*                result);

/**
 * @brief Validate and apply the client's cumulative acknowledgement.
 *
 * Both acknowledged positions are checked before either one is advanced. A
 * position older than the saved one does not move it backwards.
 *
 * @param device Device whose session is being acknowledged.
 * @param ack Batch and completion positions the client has processed.
 * @return OS_EOK if accepted, or OS_EINVALPARAMS if either position is ahead
 *         of work the device has accepted or completed.
 */
__EXTERN oserr_t
EthernetAcknowledge(
    _InOut_ EthernetDevice_t*                device,
    _In_    const struct ctt_netadapter_ack* ack);

/**
 * @brief Apply acknowledgement and batch admission without sending a reply.
 *
 * The caller must hold the adapter lock. New requests save each packet result;
 * matching retries return the saved admissions without resubmitting packets.
 *
 * @param device Authenticated session receiving the batch.
 * @param batchId Ordered batch identifier.
 * @param ack Cumulative progress to validate before processing the batch.
 * @param packets Packet descriptions in this request.
 * @param count Number of packet descriptions.
 * @param direction Receive or transmit direction for the entire batch.
 * @param admissionsOut Saved admissions on success, otherwise NULL. The caller
 *                      must use them before releasing the adapter lock.
 * @return OS_EOK if the batch was consumed or replayed, otherwise a batch error.
 */
__EXTERN oserr_t
EthernetAdmitBatch(
    _InOut_ EthernetDevice_t*                      device,
    _In_    uint64_t                               batchId,
    _In_    const struct ctt_netadapter_ack*        ack,
    _In_    const struct ctt_netadapter_packet*     packets,
    _In_    uint32_t                               count,
    _In_    enum ctt_netadapter_direction          direction,
    _Out_   const struct ctt_netadapter_admission** admissionsOut);

/**
 * @brief Process a batch of packet requests or return the saved result of a retry.
 *
 * New batch IDs must arrive in order. Retrying an existing ID is allowed only
 * when the direction, count, and every packet description match the saved
 * request. Each accepted packet reserves space for its eventual completion
 * before it is submitted, so retries cannot submit the same memory a second
 * time or change the original result.
 *
 * @param device Device receiving the request.
 * @param batchId Ordered request identifier, also used to recognize retries.
 * @param ack Client progress positions to validate before processing the batch.
 * @param packets Packet descriptions in this request.
 * @param count Number of entries in packets. Must not exceed ETHERNET_BATCH.
 * @param direction Whether these packets are for receive or transmit.
 */
__EXTERN void
EthernetSubmit(
    _InOut_ EthernetDevice_t*                   device,
    _In_    uint64_t                            batchId,
    _In_    const struct ctt_netadapter_ack*    ack,
    _In_    const struct ctt_netadapter_packet* packets,
    _In_    uint32_t                            count,
    _In_    enum ctt_netadapter_direction       direction);

/**
 * @brief Open a session or return the existing session for the same client.
 *
 * The caller must hold the adapter lock and authenticate the kernel principal.
 * Checks the request, attaches both pools and prepares the MAC queues. The
 * session gets its identity last, so a client never sees one that is half open.
 * A failure releases what was set up and leaves no session. What cannot be
 * released then is released by the next open or by EthernetCleanup.
 *
 * A repeat by the same client returns its session if it asks for the same
 * features and pools. Closed endpoints cannot open another session.
 *
 * @param device Adapter selected by the authenticated request.
 * @param message Request supplying the client endpoint and kernel principal.
 * @param request Features, MTU, filter and pools. Every feature bit must be
 *                supported by the MAC, see EthernetRegistrationConfig.Features.
 * @return OS_EOK with Session.Identity and Link ready for the reply,
 *         OS_ENOTSUPPORTED for unsupported values, OS_EBUSY if another client has
 *         the session, OS_EINVALPARAMS for a repeat that asks for something else,
 *         or the error of the pools or of the MAC prepare.
 */
__EXTERN oserr_t
EthernetOpen(
    _InOut_ EthernetDevice_t*                 device,
    _In_    const struct gracht_message*      message,
    _In_    const struct EthernetOpenRequest* request);

/**
 * @brief Start the hardware once enough receive slots have been posted.
 *
 * A running session accepts a repeat and starts nothing again. MAC start failure
 * faults the session.
 *
 * @param device Authenticated adapter protected by the adapter lock.
 * @return OS_EOK on success, OS_EBUSY if the session cannot start yet or has a
 *         fault, or the MAC start error.
 */
__EXTERN oserr_t
EthernetStart(
    _InOut_ EthernetDevice_t* device);

/**
 * @brief Close the open session after the device has stopped using its memory.
 *
 * Reset must succeed before queues and pools can be released. A saved close
 * record lets the client retry the request. If reset fails, the session stays
 * closed to new requests and we keep its queues and pools because the device
 * may still be using them.
 *
 * @param device Device whose open session is being closed.
 * @return OS_EOK on success, otherwise a reset or cleanup error.
 */
__EXTERN oserr_t
EthernetClose(
    _InOut_ EthernetDevice_t* device);

#endif //!__ETHERNET_NETADAPTER_PRIVATE_H__
