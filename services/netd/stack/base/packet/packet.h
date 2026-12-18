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
 * Packet layer: storage pools, packet views and the operations that build them.
 *
 * A packet is a view of bytes. Its storage has a separate lifetime, so several
 * packets can refer to the same immutable bytes while having different headers
 * or lengths. Only the explicit copy operations copy payload.
 *
 * A packet context is used by one worker only. Nothing in this header takes a
 * lock, calls the general-purpose allocator after setup, or touches Gracht, SHM
 * or DMA. The context is not thread safe.
 *
 * Packets are in one of two states. A BUILDING packet can be changed, and its
 * bytes cannot be read through cursors. A SEALED packet is immutable, can be
 * cloned and can be read. Sealing is one way.
 *
 * An operation that fails leaves its inputs as they were.
 *
 * Error mapping used by all operations:
 *   OS_EINVALPARAMS  bad argument, wrong packet state or an invalid reference
 *   OS_ENOENT        stale reference (the packet or storage no longer exists)
 *   OS_EBUFFER       not enough byte or slice capacity
 *   OS_EBUSY         a configured pool or credit is exhausted
 *   OS_EOVERFLOW     arithmetic or counter exhaustion
 *   OS_EPERMISSIONS  the write is not allowed on the storage
 *   OS_EOOM          setup allocation failed
 *   OS_EUNKNOWN      internal inconsistency. The context is marked faulted
 */

#ifndef __NETD_PACKET_PACKET_H__
#define __NETD_PACKET_PACKET_H__

#include "../types/ifref.h"
#include "../types/linkdefs.h"

// A packet is made of at most this many slices, which bounds every walk over it.
#define NET_PACKET_MAX_SLICES 8

// The largest number of block pools a context can have. A block pool holds
// internal storage blocks that all have the same size.
#define NET_STORAGE_MAX_BLOCK_POOLS 3

// Default limit for the total length of one packet.
#define NET_PACKET_DEFAULT_MAX_BYTES (128 * 1024)

/**
 * @brief Identifies one packet descriptor. A zero value is invalid. A
 * successful consuming operation clears the reference it was given.
 */
typedef struct NetPacketRef {
    // The ID of the packet context that issued it, which is never reused
    // inside the process.
    uint32_t Context;
    uint32_t Slot;
    // Never reused for a slot, so a stale reference can never match a later
    // packet.
    uint64_t Generation;
} NetPacketRef_t;

/**
 * @return true if the reference has a generation. It may still be stale,
 *         which only a lookup in its table can tell.
 */
static inline bool
NetPacketRefIsValid(
    _In_ const NetPacketRef_t* ref)
{
    return ref->Generation != 0;
}

#define NET_PACKET_REF_INVALID ((NetPacketRef_t) { 0, 0, 0 })

/**
 * @brief Size and number of the blocks in one internal block pool.
 */
typedef struct NetStorageBlockPoolConfig {
    uint32_t BlockSize;
    uint32_t BlockCount;
} NetStorageBlockPoolConfig_t;

/**
 * @brief The packet class, which is the kind of traffic a packet is built for:
 * data or control. It is unrelated to the block pools. Control packets (ARP,
 * neighbor discovery, ACKs and similar protocol replies) draw from a small
 * pool that data packets can never use, so that a flood of data cannot stop
 * the stack from answering. The pool is also the limit for control packets,
 * so control traffic cannot take over the context either.
 */
enum NetPacketClass {
    NET_PACKET_CLASS_DATA = 0,
    NET_PACKET_CLASS_CONTROL
};

// The number of packet classes, for an array with one entry per class.
#define NET_PACKET_CLASS_COUNT 2

/**
 * @brief The resource limits of a packet context. Everything is allocated
 * when the context is created.
 */
typedef struct NetPacketConfig {
    // The number of packet descriptors.
    uint32_t                    MaxPackets;
    // The number of external storage records, which also limits how many
    // adapter buffers the core can hold at once.
    uint32_t                    MaxExternal;
    uint32_t                    MaxPacketBytes;
    // The block pools must have strictly ascending block sizes. Block
    // memory is charged in whole blocks.
    uint32_t                    BlockPoolCount;
    NetStorageBlockPoolConfig_t BlockPools[NET_STORAGE_MAX_BLOCK_POOLS];
    // The descriptors, and the blocks of each block pool, that are set aside
    // for control packets. They are part of MaxPackets and of the BlockCount
    // of the block pool, and must be smaller than them so data packets keep
    // some. Control packets can use no more than these amounts, and data
    // packets can use no more than the rest. Zero means control packets
    // cannot be built.
    uint32_t                    ControlPackets;
    uint32_t                    ControlBlocks[NET_STORAGE_MAX_BLOCK_POOLS];
} NetPacketConfig_t;

/**
 * @brief Counters for diagnostics. The first group are gauges that return to
 * zero when everything is released. The second group only grows. They are kept
 * apart so that, for example, held external buffers are not counted as newly
 * allocated bytes.
 */
typedef struct NetPacketStats {
    // Gauges.
    uint32_t PacketsInUse;
    uint32_t ControlPacketsInUse;
    uint32_t InternalBlocksInUse;
    uint64_t InternalBytesInUse;
    uint32_t ExternalInUse;
    uint32_t ExternalReturnPending;
    uint32_t ExternalReturnFailed;

    // Totals.
    uint64_t BlockAllocations;
    uint64_t ExternalImports;
    uint64_t ExternalReturns;
    uint64_t ExternalReturnRetries;
    uint64_t CopyOperations;
    uint64_t CopiedBytes;
    uint64_t Faults;
} NetPacketStats_t;

/**
 * @brief The layers a packet records ranges for. Each range is set by the code
 * that parsed it, so a valid range is proof the layer was validated.
 */
enum NetPacketLayer {
    NET_PACKET_LAYER_LINK = 0,
    NET_PACKET_LAYER_NETWORK,
    NET_PACKET_LAYER_TRANSPORT,
    NET_PACKET_LAYER_COUNT
};

typedef struct NetPacketLayerRange {
    bool     Valid;
    uint32_t Offset;
    uint32_t Length;
} NetPacketLayerRange_t;

/**
 * @brief Result of verifying a checksum. Received frames start with UNKNOWN.
 * What the adapter reported is kept apart, in NetPacketReceiveChecksum_t, and
 * the protocol that checks a checksum records the result here.
 */
enum NetChecksumVerdict {
    NET_CHECKSUM_UNKNOWN = 0,
    NET_CHECKSUM_GOOD,
    NET_CHECKSUM_BAD
};

/**
 * @brief A checksum result with the range and protocol it was computed for.
 */
typedef struct NetPacketChecksum {
    enum NetChecksumVerdict Verdict;
    uint32_t                Offset;
    uint32_t                Length;
    uint8_t                 Protocol;
} NetPacketChecksum_t;

// The device found the TCP or UDP checksum of the frame correct, and its IPv4
// header checksum as well.
#define NET_RECEIVE_CHECKSUM_VERIFIED 0x1U
// Sum holds the sum of the frame after its Ethernet header, see
// NetChecksumInitFromReceive.
#define NET_RECEIVE_CHECKSUM_COMPLETE 0x2U

/**
 * @brief Checksum result the adapter reported for a received frame.
 */
typedef struct NetPacketReceiveChecksum {
    // NET_RECEIVE_CHECKSUM bits. Zero when nothing was reported.
    uint32_t Flags;
    // The folded one's complement sum of every byte after the Ethernet header
    // to the end of the frame, not inverted. Set with
    // NET_RECEIVE_CHECKSUM_COMPLETE.
    uint16_t Sum;
} NetPacketReceiveChecksum_t;

/**
 * @brief Information that travels with a packet but is not part of its bytes.
 * The metadata holds no socket or DMA pointer.
 */
typedef struct NetPacketMetadata {
    // Binding, ReceiveTimestamp and Framing describe where the bytes came
    // from (the origin) and are kept by every clone. Binding names the
    // adapter attachment that delivered the frame, so a reply can tell if it
    // is still the same one.
    NetBindingRef_t            Binding;
    bool                       HasReceiveTimestamp;
    uint64_t                   ReceiveTimestamp;
    enum NetLinkFraming        Framing;
    // Layers, Checksums and ReceiveChecksum describe results tied to specific
    // byte offsets, so they are only kept when the bytes are unchanged.
    NetPacketLayerRange_t      Layers[NET_PACKET_LAYER_COUNT];
    NetPacketChecksum_t        Checksums[NET_PACKET_LAYER_COUNT];
    // The checksum result of the adapter that received the frame.
    NetPacketReceiveChecksum_t ReceiveChecksum;
} NetPacketMetadata_t;

typedef struct NetPacketContext NetPacketContext_t;

/**
 * @brief Fills in a configuration with the default block pools (256 byte,
 * 2 KiB and 16 KiB blocks) and descriptor counts.
 */
__EXTERN void
NetPacketConfigDefault(
    _Out_ NetPacketConfig_t* config);

/**
 * @brief Creates a packet context and allocates all of its pools.
 *
 * @param config Limits of the context. Counts must be nonzero, block sizes
 *        strictly ascending, and MaxPacketBytes nonzero.
 * @param contextOut Receives the context on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for a bad configuration,
 *         OS_EOVERFLOW if a size calculation overflows or context IDs are used
 *         up, or OS_EOOM if allocation fails.
 */
__EXTERN oserr_t
NetPacketContextCreate(
    _In_  const NetPacketConfig_t* config,
    _Out_ NetPacketContext_t**     contextOut);

/**
 * @brief Frees a context. It refuses while any packet, internal block or
 * external record is still in use, because that memory may still be read.
 *
 * @return OS_EOK on success or OS_EBUSY if resources are live. The context is
 *         unchanged on failure.
 */
__EXTERN oserr_t
NetPacketContextDestroy(
    _In_ NetPacketContext_t* context);

/**
 * @brief Copies out the counters of the context.
 */
__EXTERN void
NetPacketGetStats(
    _In_  NetPacketContext_t* context,
    _Out_ NetPacketStats_t*   statsOut);

/**
 * @return true if an internal inconsistency was detected. A faulted context
 *         refuses new packets but still lets existing ones be released.
 */
__EXTERN bool
NetPacketContextIsFaulted(
    _In_ NetPacketContext_t* context);

/**
 * @brief Creates an empty builder. It holds no storage until the first
 * append or prepend. Headroom is space kept in front of the first block, so
 * headers can be prepended later without a new block.
 *
 * @param headroom Requested headroom in bytes. Must be smaller than the
 *        largest storage block.
 * @param packetOut Receives the reference. Must be invalid on entry and is
 *        left invalid on failure.
 * @return OS_EOK, OS_EBUFFER for too much headroom or OS_EBUSY if no
 *         descriptor is free.
 */
__EXTERN oserr_t
NetPacketCreate(
    _In_  NetPacketContext_t* context,
    _In_  uint32_t            headroom,
    _Out_ NetPacketRef_t*     packetOut);

/**
 * @brief Creates an empty builder of a given packet class. NetPacketCreate is
 * this call with NET_PACKET_CLASS_DATA. The descriptor and every block the
 * packet takes later are charged to the packet class, so a control builder
 * keeps working while data packets have used up everything they may use.
 *
 * @return The results of NetPacketCreate. OS_EBUSY also means the control
 *         descriptors are all in use, even if data descriptors are free.
 */
__EXTERN oserr_t
NetPacketCreateWithClass(
    _In_  NetPacketContext_t* context,
    _In_  enum NetPacketClass packetClass,
    _In_  uint32_t            headroom,
    _Out_ NetPacketRef_t*     packetOut);

/**
 * @brief Tells the packet class a packet was built for. Clones and copies keep
 * the packet class of their source. Imported packets are always data.
 */
__EXTERN oserr_t
NetPacketGetClass(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _Out_ enum NetPacketClass*  classOut);

/**
 * @brief Makes a sealed data packet over external read-only storage, for example an
 * adapter receive buffer. Responsibility for returning the buffer is only taken
 * on success. The bytes are exposed exactly as given.
 *
 * @param data Start of the bytes. Must be readable for length bytes and stay
 *        valid until the storage return has been completed.
 * @param length Number of bytes. Must be nonzero.
 * @param returnKey Opaque value handed back by NetStorageNextReturn (storage.h).
 * @return OS_EOK, OS_EINVALPARAMS, OS_EBUFFER if length exceeds the packet
 *         limit, or OS_EBUSY if no descriptor or external record is free.
 */
__EXTERN oserr_t
NetPacketImport(
    _In_  NetPacketContext_t* context,
    _In_  const void*         data,
    _In_  uint32_t            length,
    _In_  uint64_t            returnKey,
    _Out_ NetPacketRef_t*     packetOut);

/**
 * @brief Appends bytes to a builder. Limits and storage are checked before
 * the packet is changed. Data must not point into packet storage.
 *
 * @return OS_EOK, OS_EBUFFER if the packet or its slice table would be too
 *         large, or OS_EBUSY if no storage block is free.
 */
__EXTERN oserr_t
NetPacketAppendCopy(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef,
    _In_ const void*           data,
    _In_ uint32_t              length);

/**
 * @brief Adds header bytes in front of the packet. The existing bytes stay
 * where they are. A free headroom is used if the first block has any,
 * otherwise a new block holds the bytes. A single prepend must fit in one
 * storage block.
 */
__EXTERN oserr_t
NetPacketPrependCopy(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef,
    _In_ const void*           data,
    _In_ uint32_t              length);

/**
 * @brief Appends a range of a sealed packet to a builder without copying, by
 * adding one slice reference per source slice. The appended bytes stay
 * immutable. A builder cannot be its own source.
 */
__EXTERN oserr_t
NetPacketAppendRange(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef,
    _In_ const NetPacketRef_t* sourceRef,
    _In_ uint32_t              offset,
    _In_ uint32_t              length);

/**
 * @brief Overwrites bytes inside a builder. Every affected block must be
 * writable and used by this packet only, otherwise OS_EPERMISSIONS is returned
 * before the first byte is written. There is no copy on write.
 */
__EXTERN oserr_t
NetPacketWrite(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef,
    _In_ uint32_t              offset,
    _In_ const void*           data,
    _In_ uint32_t              length);

/**
 * @brief Freezes a builder. This validates the layout only. It does not
 * say anything about protocol or checksum validity.
 */
__EXTERN oserr_t
NetPacketSeal(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef);

/**
 * @brief Creates a sealed view of a range of a sealed packet without copying
 * any bytes. A clone of the whole packet keeps parsing metadata, a subrange
 * clone only keeps its origin.
 */
__EXTERN oserr_t
NetPacketCloneRange(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* sourceRef,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _Out_ NetPacketRef_t*       packetOut);

/**
 * @brief Copies a range of a sealed packet into a new private builder. The
 * metadata of the builder is empty except for the origin.
 *
 * @param headroom Headroom of the new builder.
 */
__EXTERN oserr_t
NetPacketCopyRange(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* sourceRef,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _In_  uint32_t              headroom,
    _Out_ NetPacketRef_t*       packetOut);

/**
 * @brief Checks that a range of a sealed packet can be copied into a memory
 * region without overlapping packet storage. Ring-buffer writers call this
 * before reserving space.
 *
 * @param destination Start of the target memory region. Must be non-NULL when
 *        length is nonzero.
 * @param destinationLength Size in bytes of destination, checked for overlap
 *        with every slice of sourceRef. Must be nonzero when length is
 *        nonzero, and may be smaller than length when space is checked
 *        separately.
 * @return OS_EOK, OS_EBUFFER if the range does not fit the packet,
 *         OS_EINVALPARAMS for a builder, a missing or zero-length destination,
 *         or an overlapping region, OS_ENOENT for a stale reference, or
 *         OS_EUNKNOWN if the packet is inconsistent (the context is faulted).
 */
__EXTERN oserr_t
NetPacketCheckCopy(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* sourceRef,
    _In_ uint32_t              offset,
    _In_ uint32_t              length,
    _In_ const void*           destination,
    _In_ size_t                destinationLength);

/**
 * @brief Copies a range of a sealed packet to caller memory. The destination
 * must not overlap packet storage.
 *
 * @param capacity Size of destination. Must be at least length.
 * @return OS_EOK, OS_EBUFFER if capacity is too small or the range does not
 *         fit the packet, or OS_EINVALPARAMS if the memory overlaps.
 */
__EXTERN oserr_t
NetPacketCopyTo(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* sourceRef,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _Out_ void*                 destination,
    _In_  size_t                capacity);

/**
 * @brief Gives up a packet and clears the reference. Storage that no slice
 * uses any more is returned to its pool. External storage then waits for its
 * backend to confirm the return, which is not reported here. All references
 * are checked before anything is changed. A valid release never fails because
 * of lack of room for cleanup.
 *
 * @return OS_EOK, OS_EINVALPARAMS or OS_ENOENT for a bad reference (the
 *         context is unchanged), or OS_EUNKNOWN if the packet is inconsistent
 *         (the packet is left in place and the context is faulted).
 */
__EXTERN oserr_t
NetPacketRelease(
    _In_    NetPacketContext_t* context,
    _InOut_ NetPacketRef_t*     packetRef);

/**
 * @brief Gives up a packet like NetPacketRelease, for a caller that can do
 * nothing about a failed release. A failure is logged here, so every module
 * reports it the same way.
 *
 * @param packetRef Packet to give up. The reference is cleared on success.
 * @param logTag Log prefix of the calling module, for example "NET-ARP".
 * @param what   What the packet is, for the log message, for example
 *               "a dropped IPv4 packet".
 */
__EXTERN void
NetPacketDiscard(
    _In_    NetPacketContext_t* context,
    _InOut_ NetPacketRef_t*     packetRef,
    _In_    const char*         logTag,
    _In_    const char*         what);

/**
 * @brief Tells if a packet is sealed.
 *
 * @return OS_EOK with sealedOut set, or the resolve error of the reference.
 */
__EXTERN oserr_t
NetPacketIsSealed(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _Out_ bool*                 sealedOut);

/**
 * @brief Reports the length of a packet in bytes.
 */
__EXTERN oserr_t
NetPacketGetLength(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _Out_ uint32_t*             lengthOut);

/**
 * @brief Metadata accessors. Layer ranges and checksum results describe
 * specific bytes, so they can only be set on a sealed packet, whose bytes and
 * layout never change afterwards (OS_EINVALPARAMS for a builder). The origin
 * can be set at any time, since it does not depend on the bytes. Ranges are
 * checked against the packet length.
 */
__EXTERN oserr_t
NetPacketGetMetadata(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _Out_ NetPacketMetadata_t*  metadataOut);

__EXTERN oserr_t
NetPacketSetOrigin(
    _In_ NetPacketContext_t*     context,
    _In_ const NetPacketRef_t*   packetRef,
    _In_ const NetBindingRef_t*  binding,
    _In_ bool                    hasTimestamp,
    _In_ uint64_t                timestamp,
    _In_ enum NetLinkFraming     framing);

__EXTERN oserr_t
NetPacketSetLayer(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef,
    _In_ enum NetPacketLayer   layer,
    _In_ uint32_t              offset,
    _In_ uint32_t              length);

__EXTERN oserr_t
NetPacketSetChecksum(
    _In_ NetPacketContext_t*     context,
    _In_ const NetPacketRef_t*   packetRef,
    _In_ enum NetPacketLayer     layer,
    _In_ enum NetChecksumVerdict verdict,
    _In_ uint32_t                offset,
    _In_ uint32_t                length,
    _In_ uint8_t                 protocol);

/**
 * @brief Records the checksum result the adapter reported for a received
 * frame. Like the other byte results it needs a sealed packet.
 * @return OS_EOK, OS_EINVALPARAMS for a builder or an unknown flag, or the
 *         resolve errors of the packet reference.
 */
__EXTERN oserr_t
NetPacketSetReceiveChecksum(
    _In_ NetPacketContext_t*               context,
    _In_ const NetPacketRef_t*             packetRef,
    _In_ const NetPacketReceiveChecksum_t* checksum);

#endif //!__NETD_PACKET_PACKET_H__
