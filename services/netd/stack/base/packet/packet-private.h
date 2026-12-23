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
 * Private records and functions of the packet layer, shared by its source
 * files:
 *
 *   context.c   the packet context
 *   packet.c    descriptors, references, reading, cloning and releasing
 *   builder.c   building packets
 *   metadata.c  class, state, origin, layers and checksum results
 *   storage.c   storage pools and the return of external storage
 *   checksum.c  summing the bytes of a packet
 *   frame.c     frames, also those that are written into a packet block
 *
 * Code outside the packet layer must use packet.h and storage.h and never
 * include this file. Host tests include it to inspect state and to place
 * generations and counts near their limits.
 *
 * Every operation that can fail follows the same order. First it validates its
 * arguments and the references it was given. Then it reserves everything it
 * needs (descriptor, storage blocks, slice room, reference counts) without
 * changing any packet. Only when all reservations hold does it change state.
 * Because of this a failed call leaves its inputs exactly as they were.
 */

#ifndef __NETD_PACKET_PACKET_PRIVATE_H__
#define __NETD_PACKET_PACKET_PRIVATE_H__

#include "packet.h"
#include "storage.h"
#include "../util/indexlist.h"
#include "../util/slot.h"

enum NetPacketState {
    NET_PACKET_FREE = 0,
    NET_PACKET_BUILDING,
    // A frame is being written into the only block of the packet (see
    // NetFrameOpenPacket). The packet has one empty slice until
    // NetFrameSealPacket, and the builder functions refuse it.
    NET_PACKET_FRAME_OPEN,
    NET_PACKET_SEALED,
    // The generation was used up. The descriptor is never reused.
    NET_PACKET_RETIRED
};

/**
 * @brief The lifetime of a storage record. A record is active while packets can
 * use its bytes, which is in the WRITABLE and READ_ONLY states. storage.c lists
 * the order of the states for internal blocks and for external storage.
 */
enum NetStorageState {
    NET_STORAGE_FREE = 0,
    // Active, and used by a packet that is still being built. The bytes may be
    // changed. Only an internal block is ever in this state.
    NET_STORAGE_WRITABLE,
    // Active, and the bytes can no longer be changed. An internal block gets
    // here when its packet is sealed. External storage starts here.
    NET_STORAGE_READ_ONLY,
    // External storage whose last slice is gone. It sits in the return list
    // until NetStorageNextReturn selects it.
    NET_STORAGE_RETURN_PENDING,
    // External storage that NetStorageNextReturn handed to the caller. The
    // caller is returning it to the backend and has not reported the result.
    NET_STORAGE_RETURNING,
    // External storage the backend could not take back. Kept forever.
    NET_STORAGE_RETURN_FAILED,
    // The generation was used up. The record is never reused.
    NET_STORAGE_RETIRED
};

/**
 * @brief The use of a contiguous part of one storage record by a packet. Each
 * slice holds exactly one reference on the storage, even if two slices
 * overlap.
 */
typedef struct NetPacketSlice {
    uint32_t Storage;
    // Ties the slice to one lifetime of the record.
    uint64_t Generation;
    uint32_t Offset;
    uint32_t Length;
} NetPacketSlice_t;

/**
 * @brief A packet descriptor. A descriptor is used by one queue or handler at
 * a time.
 */
typedef struct NetPacket {
    enum NetPacketState State;
    // The packet class (data or control) that the descriptor and the blocks
    // of the packet are charged to.
    enum NetPacketClass Class;
    uint64_t            Generation;
    // The sum of all slice lengths.
    uint32_t            Length;
    uint32_t            Headroom;
    // Kept in packet order.
    uint32_t            SliceCount;
    NetPacketSlice_t    Slices[NET_PACKET_MAX_SLICES];
    NetPacketMetadata_t Metadata;
    uint32_t            NextFree;
} NetPacket_t;

/**
 * @brief A block of bytes. Internal storage comes from one block pool and is
 * writable until the packet using it is sealed. External storage wraps memory
 * that belongs to a backend and is always read-only.
 */
typedef struct NetStorage {
    // The whole lifetime of the record. The two bools below are separate facts
    // about the record and say nothing about where it is in that lifetime.
    enum NetStorageState State;
    uint64_t             Generation;
    uint8_t*             Data;
    uint32_t             Capacity;
    // Bytes in [InitStart, InitEnd) are initialized and may be part of a
    // packet. Bytes before InitStart are reserved headroom and bytes after
    // InitEnd are unused capacity. Neither is ever readable through a packet.
    uint32_t             InitStart;
    uint32_t             InitEnd;
    uint32_t             References;
    // The kind of record: true for an external record, false for an internal
    // block. Set once at setup and never changed.
    bool                 External;
    // Which packet class an internal block is charged to: true if it was taken
    // for a control packet. Only meaningful while the block is active.
    bool                 Control;
    // Index of the block pool an internal block belongs to.
    uint32_t             BlockPool;
    uint64_t             ReturnKey;
    uint64_t             RetryAt;
    uint32_t             Attempts;
    uint32_t             NextFree;
} NetStorage_t;

struct NetPacketContext {
    uint32_t          Id;
    NetPacketConfig_t Config;
    bool              Faulted;

    NetPacket_t*      Packets;
    NetSlotFreeList_t FreePackets;

    // Internal blocks come first, grouped by block pool, followed by the
    // external records. The arrays below have one entry per block pool.
    // FirstBlock gives the first slot of each block pool.
    NetStorage_t*     Storage;
    uint32_t          StorageCount;
    uint8_t*          Arena[NET_STORAGE_MAX_BLOCK_POOLS];
    uint32_t          FirstBlock[NET_STORAGE_MAX_BLOCK_POOLS];
    NetSlotFreeList_t FreeBlocks[NET_STORAGE_MAX_BLOCK_POOLS];
    uint32_t          ControlBlocksInUse[NET_STORAGE_MAX_BLOCK_POOLS];
    uint32_t          FirstExternal;
    NetSlotFreeList_t FreeExternals;

    // First-in first-out list of external storage waiting for its backend.
    // ReturnLinks has one entry per storage record and holds the place of a
    // record in the list. Only external records are ever on it.
    NetIndexList_t    Returns;
    NetIndexLink_t*   ReturnLinks;

    NetPacketStats_t  Stats;
};

/**
 * Implemented in context.c.
 */

/**
 * @brief Marks a context as faulted after an internal inconsistency, and logs it.
 */
void
NetPacketFault(
    _In_ NetPacketContext_t* context,
    _In_ const char*         operation);

/**
 * Implemented in packet.c.
 */

/**
 * @brief Resolves a reference to its descriptor.
 *
 * @return OS_EOK, OS_EINVALPARAMS for an invalid or foreign reference or
 *         OS_ENOENT for a stale one.
 */
oserr_t
NetPacketResolve(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* ref,
    _Out_ NetPacket_t**         packetOut);

/**
 * @brief Resolves a slice to its live storage record. A slice that does not
 * match its storage means the packet is inconsistent, which faults the context.
 */
oserr_t
NetPacketResolveSlice(
    _In_  NetPacketContext_t*     context,
    _In_  const NetPacketSlice_t* slice,
    _Out_ NetStorage_t**          storageOut);

/**
 * @brief Takes a free descriptor for a packet class and returns it in the given
 * state, with a new reference.
 *
 * @return OS_EOK, OS_EBUSY if no descriptor of the class is free, or
 *         OS_EUNKNOWN if the context is faulted.
 */
oserr_t
NetPacketAllocate(
    _In_  NetPacketContext_t* context,
    _In_  enum NetPacketState state,
    _In_  enum NetPacketClass packetClass,
    _Out_ NetPacket_t**       packetOut,
    _Out_ NetPacketRef_t*     refOut);

/**
 * @brief Checks every invariant of a packet: slice lengths add up to the
 * packet length, every slice is inside the initialized range of live storage,
 * and the storage reference counts cover the slices. Sealing runs it, so a
 * packet that is sealed is known to be consistent.
 *
 * @return OS_EOK if the packet is consistent, OS_EUNKNOWN if not, or the
 *         resolve error of the reference.
 */
oserr_t
NetPacketValidate(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef);

/**
 * @brief Tells if caller memory points into the internal storage pools. Raw
 * input must not, since an operation would then read bytes it is about to
 * change. External memory cannot be checked here, so that is part of the
 * caller contract.
 */
bool
NetPacketOverlapsPools(
    _In_ NetPacketContext_t* context,
    _In_ const void*         data,
    _In_ size_t              length);

/**
 * @brief Extracts the slices that cover [offset, offset + length) of a packet.
 * The range must already be checked.
 *
 * @param slices Receives up to NET_PACKET_MAX_SLICES slices.
 * @return The number of slices written.
 */
uint32_t
NetPacketExtractSlices(
    _In_  const NetPacket_t* packet,
    _In_  uint32_t           offset,
    _In_  uint32_t           length,
    _Out_ NetPacketSlice_t*  slices);

/**
 * @brief Checks that adding one reference per slice cannot overflow any count.
 * Repeated slices of one storage are combined into one check.
 *
 * @return OS_EOK, OS_EOVERFLOW, or the error of NetPacketResolveSlice.
 */
oserr_t
NetPacketCheckReferences(
    _In_ NetPacketContext_t*     context,
    _In_ const NetPacketSlice_t* slices,
    _In_ uint32_t                count);

/**
 * @brief Adds one reference per slice. NetPacketCheckReferences must have
 * succeeded for the same slices.
 */
void
NetPacketAddReferences(
    _In_ NetPacketContext_t*     context,
    _In_ const NetPacketSlice_t* slices,
    _In_ uint32_t                count);

/**
 * @brief Remembers where the last span lookup ended, so a cursor that moves
 * forward does not search from the first slice again.
 */
typedef struct NetPacketSliceHint {
    uint32_t Index;
    uint32_t Start;
} NetPacketSliceHint_t;

/**
 * @brief Finds the contiguous bytes that start at packet offset, ending at the
 * end of the slice or at limit, whichever is first. The pointer is only valid
 * while the packet exists and must be used before the packet is released.
 *
 * @param hint Optional search hint, updated on success.
 * @return OS_EOK, or OS_EBUFFER if offset is not below limit or limit is past
 *         the packet end.
 */
oserr_t
NetPacketSpanAt(
    _In_    NetPacketContext_t*   context,
    _In_    const NetPacket_t*    packet,
    _In_    uint32_t              offset,
    _In_    uint32_t              limit,
    _InOut_ NetPacketSliceHint_t* hint,
    _Out_   const uint8_t**       dataOut,
    _Out_   uint32_t*             lengthOut);

/**
 * @brief Copies a range of a packet that was already range-checked to memory.
 */
oserr_t
NetPacketCopyOut(
    _In_  NetPacketContext_t* context,
    _In_  const NetPacket_t*  packet,
    _In_  uint32_t            offset,
    _In_  uint32_t            length,
    _Out_ void*               destination);

/**
 * Inline helpers that several files of the packet layer use.
 */

/**
 * @brief Checks that [offset, offset + length) is inside a total length
 * without computing an end that could overflow.
 */
static inline bool
NetRangeFits(
    _In_ uint32_t total,
    _In_ uint32_t offset,
    _In_ uint32_t length)
{
    return offset <= total && length <= total - offset;
}

/**
 * @brief Resolves a reference and requires the packet to be in one state.
 *
 * @return OS_EOK, the error of NetPacketResolve, or OS_EINVALPARAMS if the
 *         packet is in another state.
 */
static inline oserr_t
NetPacketResolveInState(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* ref,
    _In_  enum NetPacketState   state,
    _Out_ NetPacket_t**         packetOut)
{
    oserr_t oserr = NetPacketResolve(context, ref, packetOut);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if ((*packetOut)->State != state) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

/**
 * @brief Counts one copy of bytes in the statistics of the context.
 */
static inline void
NetPacketCountCopy(
    _In_ NetPacketContext_t* context,
    _In_ uint32_t            bytes)
{
    context->Stats.CopyOperations++;
    context->Stats.CopiedBytes += bytes;
}

/**
 * Implemented in metadata.c.
 */

/**
 * @brief Copies the origin of a packet (binding, receive time and framing) and
 * clears the parsing results, which are tied to specific bytes.
 */
void
NetPacketCopyOrigin(
    _Out_ NetPacketMetadata_t*       to,
    _In_  const NetPacketMetadata_t* from);

/**
 * Storage records. The two inline checks come first, the rest is implemented
 * in storage.c.
 */

/**
 * @brief Tells if packets can use the bytes of a record, which is the case
 * from the moment it is taken until its last slice is dropped.
 */
static inline bool
NetStorageIsActive(
    _In_ const NetStorage_t* storage)
{
    return storage->State == NET_STORAGE_WRITABLE || storage->State == NET_STORAGE_READ_ONLY;
}

/**
 * @brief Tells if a packet may change the bytes of a storage record. The
 * record must still be writable, and the slice of the packet must be the only
 * one that uses it.
 */
static inline bool
NetStorageIsPrivateWritable(
    _In_ const NetStorage_t* storage)
{
    return storage->State == NET_STORAGE_WRITABLE && storage->References == 1;
}

/**
 * @brief Allocates the storage records and the arena of every block pool, and
 * puts all records on their free lists.
 *
 * @return OS_EOK, OS_EOVERFLOW if a size calculation overflows or OS_EOOM. On
 *         failure some memory may already be allocated, so the caller must
 *         still call NetStorageDestroy.
 */
oserr_t
NetStorageInit(
    _In_ NetPacketContext_t* context);

/**
 * @brief Frees the arenas and the storage records. Safe to call after a failed
 * NetStorageInit.
 */
void
NetStorageDestroy(
    _In_ NetPacketContext_t* context);

/**
 * @brief Selects the block pool with the smallest blocks of at least
 * minBytes.
 *
 * @return The index of the block pool, or NET_SLOT_NONE if no block pool has
 *         blocks that large.
 */
uint32_t
NetStorageSelectBlockPool(
    _In_ NetPacketContext_t* context,
    _In_ uint32_t            minBytes);

/**
 * @brief Counts the blocks of a block pool that a packet class may still
 * take. Control packets may take what is left of the control blocks. Data
 * packets may take the free blocks that are not needed to fill the control
 * blocks, so the control blocks stay available however many data blocks are
 * in use.
 */
uint32_t
NetStorageGetAvailableBlocks(
    _In_ NetPacketContext_t* context,
    _In_ uint32_t            blockPool,
    _In_ enum NetPacketClass packetClass);

/**
 * @brief Takes a free block of a block pool and charges it to a packet class.
 * The block is WRITABLE and has no references or initialized bytes. The caller
 * checked beforehand with NetStorageGetAvailableBlocks that a block may be
 * taken, so a failure here is an inconsistency and faults the context.
 */
oserr_t
NetStorageTakeBlock(
    _In_  NetPacketContext_t* context,
    _In_  uint32_t            blockPool,
    _In_  enum NetPacketClass packetClass,
    _Out_ uint32_t*           slotOut);

/**
 * @brief Takes a free external record and fills it in as READ_ONLY storage
 * with no references.
 *
 * @return OS_EOK or OS_EBUSY if no record is free.
 */
oserr_t
NetStorageTakeExternal(
    _In_  NetPacketContext_t* context,
    _In_  const void*         data,
    _In_  uint32_t            length,
    _In_  uint64_t            returnKey,
    _Out_ uint32_t*           slotOut);

/**
 * @brief Drops count slice references from an active record, as part of a
 * release that was already checked. At zero, an internal block returns to its
 * block pool and external storage becomes RETURN_PENDING.
 */
void
NetStorageDrop(
    _In_ NetPacketContext_t* context,
    _In_ NetStorage_t*       storage,
    _In_ uint32_t            slot,
    _In_ uint32_t            count);

#endif //!__NETD_PACKET_PACKET_PRIVATE_H__
