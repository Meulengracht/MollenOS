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

#ifndef __ETHERNET_NETADAPTER_H__
#define __ETHERNET_NETADAPTER_H__

#include <ctt_netadapter_service.h>
#include <gracht/server.h>

#include "phy.h"

// Packet slots and protocol state are private to the common adapter code.
DECL_STRUCT(EthernetDevice);
DECL_STRUCT(EthernetSlot);
struct EthernetAdapterState;
struct DMAContext;

// Most packet slots in one pool, and so the most packets a MAC may hold for
// one direction at a time. A MAC that keeps its own list of waiting receive
// slots needs room for this many.
#define ETHERNET_SLOTS 128

// Largest Ethernet payload supported by this adapter, in bytes.
#define ETHERNET_MTU         1500
#define ETHERNET_HEADER_SIZE 14U
#define ETHERNET_FCS_SIZE    4U

// Minimum transmitted frame, excluding the FCS appended by the MAC.
#define ETHERNET_MIN_FRAME_SIZE (64U - ETHERNET_FCS_SIZE)

// Largest frame: 1500 payload bytes and a 14-byte header. Excludes the FCS.
// VLAN tags and jumbo frames are not supported by this configuration.
#define ETHERNET_FRAME_SIZE (ETHERNET_MTU + ETHERNET_HEADER_SIZE)

/**
 * @brief MAC requirements used when publishing an adapter and opening a session.
 * Common packet, replay and completion capacities remain fixed framework limits.
 * The layout values are reported to the client in get_info, and the common
 * code checks every packet against them before the MAC sees it.
 */
struct EthernetRegistrationConfig {
    // Minimum posted RX slots before Start. Zero permits starting without RX slots.
    uint32_t MinRxSlots;
    // Bytes the MAC needs in front of each frame, in both directions. Covers
    // a header the card writes in front of a received frame, or one the MAC
    // writes in front of a frame it sends.
    uint32_t Headroom;
    // Bytes the MAC needs after a full-size frame in an RX slot.
    uint32_t Tailroom;
    // Power of two that the start of each frame must be a multiple of. Zero
    // or one allows any address.
    uint32_t BufferAlignment;
    // Optional features the MAC implements, as CTT_NETADAPTER_FEATURE bits.
    // Only TX_CHECKSUM and RX_CHECKSUM are accepted.
    uint64_t Features;
    // Kind of link that get_info reports to the client. Zero reports WIRED.
    enum ctt_netadapter_medium Medium;
};

/**
 * @brief Checksum the client asked the MAC to fill into a TX frame. See
 * EthernetPacketTxChecksum.
 */
struct EthernetTxChecksum {
    // Frame offset of the first byte to sum.
    uint16_t Start;
    // Offset of the 16-bit checksum field, counted from Start.
    uint16_t Offset;
    // A computed zero must be sent as 0xFFFF (UDP).
    bool     Udp;
};

/**
 * @brief Checksum result of a received frame. See EthernetCompleteReceive.
 */
struct EthernetRxChecksum {
    // CTT_NETADAPTER_COMPLETION_FLAG bits. Zero reports nothing.
    uint32_t Flags;
    // Sum for RX_CHECKSUM_COMPLETE, otherwise zero.
    uint16_t Sum;
};

/**
 * @brief Hardware operations called with the adapter lock held.
 * All callbacks but BatchEnd are required. The callbacks must not take the
 * adapter lock again.
 */
struct EthernetOperations {
    // Called while a client opens a session, after both pools were mapped and
    // before the client gets its session. Prepare may leave partial state on
    // failure. Stop must handle that state.
    oserr_t (*Prepare)(EthernetDevice_t* device);
    oserr_t (*Start)(EthernetDevice_t* device);
    // Called when the session closes, after a failed Prepare and when the adapter
    // is cleaned up. The next Prepare belongs to a new session with other pools.
    // OS_EOK confirms that hardware can no longer access packet storage and
    // the MAC has cleared all slot references.
    oserr_t (*Stop)(EthernetDevice_t* device);
    // The slot is valid until completion or successful Stop. OS_EINPROGRESS
    // means hardware may have seen the packet. Other errors
    // must leave it unused so the common code can cancel its admission.
    oserr_t (*Submit)(EthernetDevice_t* device, EthernetSlot_t* slot);
    // Fill the complete link on success. Output is ignored on failure.
    oserr_t (*ReadLink)(EthernetDevice_t* device, struct PhyLink* link);
    // Process bounded work and report finished slots through EthernetComplete.
    void (*Poll)(EthernetDevice_t* device);
    // Optional, may be NULL. Called once after the last Submit of a batch
    // from the client, also when packets of the batch were refused. A MAC
    // that gathers the packets of a batch hands them to its card here, for
    // example with one doorbell write or one message. Not called for a batch
    // that is answered from the saved results of an earlier request.
    void (*BatchEnd)(EthernetDevice_t* device);
};

/**
 * @brief MAC callbacks and context for one adapter, with private common state.
 * Initialize Operations and Controller in zeroed storage before registration.
 * Dma is the MAC's open DMA context, or NULL. With a context, the common code
 * maps every packet slot of a session for the MAC's device, so the
 * card can read and write client frames directly (see EthernetPacketBeginDma).
 * Without one, the MAC copies frames through the CPU. Set Dma before
 * registration and keep it open until EthernetCleanup has succeeded.
 * Common is managed only by the common adapter code. Hold the adapter lock
 * when calling adapter operations or accessing accepted packet slots.
 */
struct EthernetDevice {
    const struct EthernetOperations* Operations;
    void*                            Controller;
    struct DMAContext*               Dma;
    struct EthernetAdapterState*     Common;
};

/**
 * @brief Where the mapped pool of one direction lies in shared memory. A MAC
 * whose card is driven by another program passes this on, so that program
 * can reach the frames without a copy. See EthernetPoolMemory.
 */
struct EthernetPoolMemory {
    // Handle this program holds on the shared memory of the pool.
    uuid_t   Handle;
    // First byte of slot 0 in that memory.
    size_t   Offset;
    // Bytes per slot, and the number of slots that follow each other.
    uint32_t SlotSize;
    uint32_t SlotCount;
};

/**
 * @brief Reason a received frame was discarded without completing a slot.
 */
enum EthernetReceiveDrop {
    // Destination does not match the configured receive filter.
    EthernetReceiveFiltered,
    // No receive slot is available for the frame.
    EthernetReceiveNoBuffer,
    // Hardware reported an invalid length or a frame error.
    EthernetReceiveError
};

/**
 * @brief Serialize registry, protocol, PHY and MAC work.
 */
__EXTERN void
EthernetLock(void);

/**
 * @brief Release the adapter lock held by the current executor.
 */
__EXTERN void
EthernetUnlock(void);

/**
 * @brief Get the module server used for directed adapter events.
 * @return Module server initialized by the module runtime.
 */
__EXTERN gracht_server_t*
EthernetServer(void);

/**
 * @brief Find a published adapter while holding the adapter lock.
 * @param deviceId Device identifier assigned by deviced.
 * @return Published adapter, or NULL if deviceId is not registered.
 */
__EXTERN EthernetDevice_t*
EthernetFindDevice(
    _In_ uuid_t deviceId);

/**
 * @brief Initialize adapter locking and register the protocol with the server.
 * Call once after the module server has been created, before publishing adapters.
 * @return OS_EOK, or OS_EUNKNOWN if protocol registration fails.
 */
__EXTERN oserr_t
EthernetServiceInitialize(void);

/**
 * @brief Allocate common state and publish an adapter with a valid unicast MAC.
 * The caller must validate mac and initialize the hardware callbacks first.
 * Common must be NULL. On failure the adapter stays unpublished.
 * @param device Adapter protected by the adapter lock.
 * @param deviceId Device identifier assigned by deviced.
 * @param mac Six-byte firmware or bootloader MAC address.
 * @param config MAC requirements copied during registration. Must be supplied.
 * @return OS_EOK on success, OS_EINVALPARAMS if MinRxSlots exceeds the common
 *         RX slot capacity, the alignment is not a power of two or the room
 *         is too large, OS_ENOTSUPPORTED for an unknown feature bit, or
 *         OS_EOOM if common state cannot be allocated.
 */
__EXTERN oserr_t
EthernetRegister(
    _InOut_ EthernetDevice_t*                        device,
    _In_    uuid_t                                   deviceId,
    _In_    const uint8_t*                           mac,
    _In_    const struct EthernetRegistrationConfig* config);

/**
 * @brief Remove an adapter from lookup before beginning destruction.
 * @param device Adapter protected by the adapter lock.
 */
__EXTERN void
EthernetUnregister(
    _In_ EthernetDevice_t* device);

/**
 * @brief Unpublish an adapter and release all common packet and session state.
 *
 * Stops prepared queues before releasing packet storage. The MAC must first
 * stop any hardware initialized outside the Prepare callback. On a stop or
 * memory release error, the adapter stays unpublished and remaining state
 * stays allocated for another cleanup attempt. Success clears Common.
 * Safe before registration, after failed registration, and after cleanup.
 *
 * @param device Adapter protected by the adapter lock.
 * @return OS_EOK after cleanup, otherwise the stop or memory release error.
 */
__EXTERN oserr_t
EthernetCleanup(
    _InOut_ EthernetDevice_t* device);

/**
 * @brief Read the link through the MAC callback and report a changed snapshot.
 * @param device Adapter protected by the adapter lock.
 * @return OS_EOK on success, OS_EOVERFLOW if the link sequence is exhausted,
 *         or the callback error. Errors fault the session and keep the saved link.
 */
__EXTERN oserr_t
EthernetReadConfiguration(
    _InOut_ EthernetDevice_t* device);

/**
 * @brief Confirm MAC DMA stop before completing every queued slot as cancelled.
 * May also be called before registration to stop partially initialized hardware.
 * @param device Adapter protected by the adapter lock.
 * @return OS_EOK after cancellation, or the MAC stop error. Failed stop leaves
 *         packet storage and pending completions unchanged for another attempt.
 */
__EXTERN oserr_t
EthernetQueuesReset(
    _InOut_ EthernetDevice_t* device);

/**
 * @brief Poll bounded MAC work and push newly completed journal entries.
 * @param device Adapter protected by the adapter lock.
 */
__EXTERN void
EthernetPoll(
    _In_ EthernetDevice_t* device);

/**
 * @brief Block new packets and report the first session fault. The client also gets
 * the fault with every drain_end until the session closes.
 * @param device Adapter protected by the adapter lock.
 * @param status Failure to report. Must not be OS_EOK.
 */
__EXTERN void
EthernetFault(
    _InOut_ EthernetDevice_t* device,
    _In_    oserr_t           status);

/**
 * @brief Get the CPU address of an accepted packet slot.
 *
 * A MAC that copies frames reads TX bytes before descriptor publication and
 * writes RX bytes before completion. A MAC that uses EthernetPacketBeginDma
 * reads received bytes only after EthernetPacketEndDma. The address is valid
 * until completion or successful MAC stop. The registered headroom in front
 * of this address and the bytes after the frame up to the end of the slot
 * belong to the slot as well, and the MAC may write them in both directions.
 *
 * The caller must hold the adapter lock and supply a slot passed to Submit.
 * Packet bounds have already been checked during admission.
 *
 * @param slot Slot whose packet bytes are requested.
 * @return CPU address of the slot's packet data.
 */
__EXTERN void*
EthernetPacketBytes(
    _In_ EthernetSlot_t* slot);

/**
 * @brief Get where an accepted packet lies in its pool.
 * @param slot Accepted packet slot protected by the adapter lock.
 * @param slotIndexOut Receives the index of the slot in its pool.
 * @param offsetOut Receives the bytes from the start of the slot to the
 *                  start of the frame.
 */
__EXTERN void
EthernetPacketPosition(
    _In_  const EthernetSlot_t* slot,
    _Out_ uint32_t*             slotIndexOut,
    _Out_ uint32_t*             offsetOut);

/**
 * @brief Get the memory of the mapped pool of one direction.
 *
 * A session has one pool per direction and keeps both until it is closed. What
 * this returns therefore holds from Prepare until Stop has succeeded.
 *
 * @param device Registered adapter protected by the adapter lock.
 * @param receive true for the RX pool, false for the TX pool.
 * @param memoryOut Receives the handle and the slot layout. Zeroed on failure.
 * @return OS_EOK, or OS_ENOENT if no pool of that direction is mapped.
 */
__EXTERN oserr_t
EthernetPoolMemory(
    _In_  const EthernetDevice_t*    device,
    _In_  bool                       receive,
    _Out_ struct EthernetPoolMemory* memoryOut);

/**
 * @brief Get the number of slot bytes after the start of the frame. For TX
 * this is at least the frame length. For RX it is at least a full-size frame
 * plus the registered tailroom.
 * @param slot Accepted packet slot protected by the adapter lock.
 * @return Bytes from the frame start to the end of the slot.
 */
__EXTERN uint32_t
EthernetPacketSpace(
    _In_ const EthernetSlot_t* slot);

/**
 * @brief Get the checksum the client asked for in an accepted TX packet.
 * Only a session that enabled CTT_NETADAPTER_FEATURE_TX_CHECKSUM can ask.
 * Start and Offset have been checked against the frame length.
 * @param slot Accepted packet slot protected by the adapter lock.
 * @param checksum Receives the request. Zeroed when there is none.
 * @return true if the MAC must fill a checksum into this frame.
 */
__EXTERN bool
EthernetPacketTxChecksum(
    _In_  const EthernetSlot_t*      slot,
    _Out_ struct EthernetTxChecksum* checksum);

/**
 * @brief Check whether the session enabled an optional feature.
 * @param device Registered adapter protected by the adapter lock.
 * @param feature One CTT_NETADAPTER_FEATURE bit.
 * @return true if the session asked for the feature at open.
 */
__EXTERN bool
EthernetFeatureEnabled(
    _In_ const EthernetDevice_t* device,
    _In_ uint64_t                feature);

/**
 * @brief Check whether a slot is mapped for the MAC's device.
 * Every slot of a pool is mapped when the device has a DMA context.
 * @param slot Accepted packet slot protected by the adapter lock.
 * @return true if EthernetPacketBeginDma can be used for this slot.
 */
__EXTERN bool
EthernetPacketHasDma(
    _In_ const EthernetSlot_t* slot);

/**
 * @brief Give part of an accepted slot to the card before its descriptor is
 * written. Does the cache work for the range, or the copy into a bounce
 * buffer when the kernel had to use one for this slot.
 *
 * The range starts headroom bytes in front of the frame and is length bytes
 * long. It must lie within the slot. Only one range per slot can be given at
 * a time. A receive slot can be given again after EthernetPacketEndDma, for
 * example when the card wrote a frame the MAC throws away.
 *
 * @param slot Accepted, mapped slot protected by the adapter lock.
 * @param headroom Bytes in front of the frame where the range starts.
 * @param length Bytes in the range. Must be nonzero.
 * @param addressOut Receives the device address of the first byte.
 * @return OS_EOK, OS_EINVALPARAMS for a range outside the slot,
 *         OS_ENOTSUPPORTED for an unmapped slot, OS_EBUSY if the slot already
 *         has an open range, or the DMA error. The slot is unchanged on failure.
 */
__EXTERN oserr_t
EthernetPacketBeginDma(
    _In_  EthernetSlot_t* slot,
    _In_  uint32_t        headroom,
    _In_  uint32_t        length,
    _Out_ uint64_t*       addressOut);

/**
 * @brief Take a slot back from the card once its transfer has finished or the
 * card has been confirmed stopped. For a receive slot, call this before
 * reading what the card wrote.
 *
 * Completion and successful stop end a range that is still open with zero
 * completed bytes, so a MAC only calls this when it needs the bytes.
 *
 * @param slot Slot with an open range, protected by the adapter lock.
 * @param completed Bytes the card finished, counted from the start of the
 *                  range. Zero for a cancelled transfer.
 * @return OS_EOK, OS_EINVALPARAMS if completed is larger than the range,
 *         OS_ENOENT if no range is open, or the DMA error. On failure the range
 *         stays open and the call can be repeated.
 */
__EXTERN oserr_t
EthernetPacketEndDma(
    _In_ EthernetSlot_t* slot,
    _In_ uint32_t        completed);

/**
 * @brief Get the accepted frame length or receive capacity in bytes.
 * @param slot Accepted packet slot protected by the adapter lock.
 * @return TX frame length, or RX capacity available for a received frame.
 */
__EXTERN uint32_t
EthernetPacketLength(
    _In_ const EthernetSlot_t* slot);

/**
 * @brief Check whether an accepted slot is for received frames.
 * @param slot Accepted packet slot protected by the adapter lock.
 * @return true for RX, false for TX.
 */
__EXTERN bool
EthernetPacketIsReceive(
    _In_ const EthernetSlot_t* slot);

/**
 * @brief Count a received frame discarded without completing a packet slot.
 * @param device Registered adapter protected by the adapter lock.
 * @param reason Receive filter, buffer availability, or hardware error result.
 */
__EXTERN void
EthernetReportReceiveDrop(
    _InOut_ EthernetDevice_t*        device,
    _In_    enum EthernetReceiveDrop reason);

/**
 * @brief Record the one final result for a packet and release its slot for reuse.
 *
 * A completion entry was reserved when the packet was accepted, so this can
 * also record cancellations during reset without allocating memory. A slot
 * that has already received a result is ignored. A DMA range the MAC left
 * open is ended with zero completed bytes. If that fails, the failure is
 * logged and reported as a fault, and the range is ended again before the
 * slot is admitted next, or when the pool is released.
 *
 * @param device Device whose session contains the packet.
 * @param slot Packet slot being completed.
 * @param status Final packet result.
 * @param length Number of frame bytes transferred on success. Ignored on error.
 */
__EXTERN void
EthernetComplete(
    _InOut_ EthernetDevice_t* device,
    _InOut_ EthernetSlot_t*   slot,
    _In_    oserr_t           status,
    _In_    uint32_t          length);

/**
 * @brief Complete a received frame together with its checksum result.
 *
 * Works like EthernetComplete with OS_EOK. The result is sent to the client
 * only when the session enabled CTT_NETADAPTER_FEATURE_RX_CHECKSUM, and is
 * dropped otherwise, so the MAC need not check the feature itself.
 *
 * @param device Device whose session contains the packet.
 * @param slot Receive slot being completed.
 * @param length Number of frame bytes received.
 * @param checksum Checksum result of the frame. Flags may be zero.
 */
__EXTERN void
EthernetCompleteReceive(
    _InOut_ EthernetDevice_t*                device,
    _InOut_ EthernetSlot_t*                  slot,
    _In_    uint32_t                         length,
    _In_    const struct EthernetRxChecksum* checksum);

#endif //!__ETHERNET_NETADAPTER_H__
