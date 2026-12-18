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
 * Building packets: creating a builder, appending and prepending bytes,
 * overwriting them, copying a range of another packet into a new builder, and
 * sealing. See packet.h for the rules of each operation.
 */

#include <ddk/utils.h>
#include <string.h>

#include "packet-private.h"

oserr_t
NetPacketCreate(
    _In_  NetPacketContext_t* context,
    _In_  uint32_t            headroom,
    _Out_ NetPacketRef_t*     packetOut)
{
    return NetPacketCreateWithClass(context, NET_PACKET_CLASS_DATA, headroom, packetOut);
}

oserr_t
NetPacketCreateWithClass(
    _In_  NetPacketContext_t* context,
    _In_  enum NetPacketClass packetClass,
    _In_  uint32_t            headroom,
    _Out_ NetPacketRef_t*     packetOut)
{
    NetPacketRef_t ref;
    NetPacket_t*   packet;
    uint32_t       largest;
    oserr_t        oserr;

    if (context == NULL || packetOut == NULL || NetPacketRefIsValid(packetOut) ||
        (packetClass != NET_PACKET_CLASS_DATA && packetClass != NET_PACKET_CLASS_CONTROL)) {
        return OS_EINVALPARAMS;
    }

    largest = context->Config.BlockPools[context->Config.BlockPoolCount - 1].BlockSize;
    if (headroom >= largest) {
        return OS_EBUFFER;
    }

    oserr = NetPacketAllocate(context, NET_PACKET_BUILDING, packetClass, &packet, &ref);
    if (oserr != OS_EOK) {
        return oserr;
    }
    packet->Headroom = headroom;
    *packetOut = ref;
    return OS_EOK;
}

// Checks that a packet may grow by add bytes.
static oserr_t
__CheckGrowth(
    _In_ NetPacketContext_t* context,
    _In_ const NetPacket_t*  packet,
    _In_ uint32_t            add)
{
    uint64_t total = (uint64_t)packet->Length + add;

    if (total > UINT32_MAX) {
        return OS_EOVERFLOW;
    }
    if (total > context->Config.MaxPacketBytes) {
        return OS_EBUFFER;
    }
    return OS_EOK;
}

// Finds how many bytes can be appended to the last slice without a new block.
// That needs storage the packet may still change, and the slice has to end at
// the end of the initialized bytes.
static oserr_t
__TailRoom(
    _In_  NetPacketContext_t* context,
    _In_  const NetPacket_t*  packet,
    _Out_ uint32_t*           roomOut)
{
    const NetPacketSlice_t* last;
    NetStorage_t*           storage;
    oserr_t                 oserr;

    *roomOut = 0;
    if (packet->SliceCount == 0) {
        return OS_EOK;
    }

    last = &packet->Slices[packet->SliceCount - 1];
    oserr = NetPacketResolveSlice(context, last, &storage);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (NetStorageIsPrivateWritable(storage) && last->Offset + last->Length == storage->InitEnd) {
        *roomOut = storage->Capacity - storage->InitEnd;
    }
    return OS_EOK;
}

// Picks the block pool for the next block of a plan. need is the headroom plus
// all bytes that are left. First choice is the block pool with the smallest
// blocks that has a free block that holds all of it. Otherwise the block pool
// with the largest blocks that has a free block with room behind the headroom
// is picked, and the bytes that do not fit are left for further blocks.
static uint32_t
__SelectPlanBlockPool(
    _In_ const NetPacketConfig_t* config,
    _In_ const uint32_t*          available,
    _In_ uint64_t                 need,
    _In_ uint32_t                 headroom)
{
    uint32_t i;

    for (i = 0; i < config->BlockPoolCount; i++) {
        if (available[i] != 0 && config->BlockPools[i].BlockSize >= need) {
            return i;
        }
    }

    for (i = config->BlockPoolCount; i > 0; i--) {
        if (available[i - 1] != 0 && config->BlockPools[i - 1].BlockSize > headroom) {
            return i - 1;
        }
    }
    return NET_SLOT_NONE;
}

// Describes the blocks a growth needs. The plan is built before any block is
// taken, so a failure does not leave a partial change behind.
typedef struct __BlockPlan {
    uint32_t Count;
    // For each block: its block pool, the offset of its first byte and the
    // number of bytes it gets.
    uint32_t BlockPool[NET_PACKET_MAX_SLICES];
    uint32_t Start[NET_PACKET_MAX_SLICES];
    uint32_t Bytes[NET_PACKET_MAX_SLICES];
} __BlockPlan_t;

// Plans the blocks for bytes that did not fit into the tail room. Each step
// picks a block pool with __SelectPlanBlockPool, so a large append can be
// served by several smaller blocks. The plan only counts blocks that the packet
// class of the packet may still take.
static oserr_t
__PlanBlocks(
    _In_  NetPacketContext_t* context,
    _In_  const NetPacket_t*  packet,
    _In_  uint32_t            remaining,
    _Out_ __BlockPlan_t*      plan)
{
    const NetPacketConfig_t* config = &context->Config;
    uint32_t                 available[NET_STORAGE_MAX_BLOCK_POOLS];
    uint32_t                 i;

    memset(plan, 0, sizeof(__BlockPlan_t));

    for (i = 0; i < config->BlockPoolCount; i++) {
        available[i] = NetStorageGetAvailableBlocks(context, i, packet->Class);
    }

    while (remaining != 0) {
        uint32_t headroom;
        uint32_t blockPool;
        uint32_t usable;
        uint32_t bytes;

        if (packet->SliceCount + plan->Count >= NET_PACKET_MAX_SLICES) {
            return OS_EBUFFER;
        }

        // Headroom only applies to the first block of an empty packet.
        headroom = (packet->SliceCount == 0 && plan->Count == 0) ? packet->Headroom : 0;
        blockPool = __SelectPlanBlockPool(config, available, (uint64_t)headroom + remaining, headroom);
        if (blockPool == NET_SLOT_NONE) {
            return OS_EBUSY;
        }

        usable = config->BlockPools[blockPool].BlockSize - headroom;
        bytes = remaining < usable ? remaining : usable;

        plan->BlockPool[plan->Count] = blockPool;
        plan->Start[plan->Count] = headroom;
        plan->Bytes[plan->Count] = bytes;
        plan->Count++;
        available[blockPool]--;
        remaining -= bytes;
    }
    return OS_EOK;
}

// Where the bytes of an append come from: a raw buffer, or a range of a packet.
typedef struct __CopySource {
    const uint8_t*     Raw;
    const NetPacket_t* Packet;
    // The position of the next byte to read.
    uint32_t           Offset;
} __CopySource_t;

// Copies the next length bytes of a source to memory and moves the source
// forward by that many bytes.
static oserr_t
__ReadSource(
    _In_    NetPacketContext_t* context,
    _InOut_ __CopySource_t*     source,
    _Out_   void*               destination,
    _In_    uint32_t            length)
{
    oserr_t oserr;

    if (source->Packet == NULL) {
        memcpy(destination, source->Raw + source->Offset, length);
        source->Offset += length;
        return OS_EOK;
    }

    oserr = NetPacketCopyOut(context, source->Packet, source->Offset, length, destination);
    if (oserr != OS_EOK) {
        return oserr;
    }
    source->Offset += length;
    return OS_EOK;
}

// Gives back blocks that were taken but never became part of a packet.
static void
__DropBlocks(
    _In_ NetPacketContext_t* context,
    _In_ const uint32_t*     slots,
    _In_ uint32_t            count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        NetStorageDrop(context, &context->Storage[slots[i]], slots[i], 0);
    }
}

// Copies the bytes of an append to where they will stay: first tailBytes into
// the free room behind the last slice, then the rest into the planned blocks.
// All of it lands outside the initialized ranges, so a failure part of the way
// changes nothing a reader could see.
static oserr_t
__CopyAppendBytes(
    _In_    NetPacketContext_t*  context,
    _In_    const NetPacket_t*   packet,
    _InOut_ __CopySource_t*      source,
    _In_    uint32_t             tailBytes,
    _In_    const __BlockPlan_t* plan,
    _In_    const uint32_t*      slots)
{
    uint32_t i;
    oserr_t  oserr;

    if (tailBytes != 0) {
        const NetPacketSlice_t* last = &packet->Slices[packet->SliceCount - 1];
        NetStorage_t*           storage = &context->Storage[last->Storage];

        oserr = __ReadSource(context, source, storage->Data + storage->InitEnd, tailBytes);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    for (i = 0; i < plan->Count; i++) {
        NetStorage_t* block = &context->Storage[slots[i]];

        oserr = __ReadSource(context, source, block->Data + plan->Start[i], plan->Bytes[i]);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}

// Makes the bytes that __CopyAppendBytes copied part of the packet. The last
// slice grows by tailBytes and every planned block becomes a new slice. Nothing
// here can fail.
static void
__PublishAppend(
    _In_ NetPacketContext_t*  context,
    _In_ NetPacket_t*         packet,
    _In_ uint32_t             tailBytes,
    _In_ const __BlockPlan_t* plan,
    _In_ const uint32_t*      slots)
{
    uint32_t i;

    if (tailBytes != 0) {
        NetPacketSlice_t* last = &packet->Slices[packet->SliceCount - 1];

        context->Storage[last->Storage].InitEnd += tailBytes;
        last->Length += tailBytes;
        packet->Length += tailBytes;
    }

    for (i = 0; i < plan->Count; i++) {
        NetStorage_t*     block = &context->Storage[slots[i]];
        NetPacketSlice_t* slice = &packet->Slices[packet->SliceCount++];

        block->InitStart = plan->Start[i];
        block->InitEnd = plan->Start[i] + plan->Bytes[i];
        block->References = 1;
        slice->Storage = slots[i];
        slice->Generation = block->Generation;
        slice->Offset = plan->Start[i];
        slice->Length = plan->Bytes[i];
        packet->Length += plan->Bytes[i];
    }
}

// Appends length bytes from source to a builder. The flow is: check limits,
// plan blocks, take the blocks, copy the bytes, and only then publish them.
// The order matters. Everything that can be refused is checked before a block
// is taken, and the packet is only changed once all bytes are in place, so a
// failed append leaves the packet as it was.
static oserr_t
__AppendFrom(
    _In_    NetPacketContext_t* context,
    _In_    NetPacket_t*        packet,
    _InOut_ __CopySource_t*     source,
    _In_    uint32_t            length)
{
    __BlockPlan_t plan;
    uint32_t      slots[NET_PACKET_MAX_SLICES];
    uint32_t      taken = 0;
    uint32_t      room;
    uint32_t      tailBytes;
    oserr_t       oserr;

    if (length == 0) {
        return OS_EOK;
    }

    oserr = __CheckGrowth(context, packet, length);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __TailRoom(context, packet, &room);
    if (oserr != OS_EOK) {
        return oserr;
    }

    tailBytes = room < length ? room : length;
    oserr = __PlanBlocks(context, packet, length - tailBytes, &plan);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Take the planned blocks. The plan only counted blocks that this packet
    // may take, so neither this step nor the copy is expected to fail.
    for (taken = 0; taken < plan.Count; taken++) {
        oserr = NetStorageTakeBlock(context, plan.BlockPool[taken], packet->Class, &slots[taken]);
        if (oserr != OS_EOK) {
            goto cleanup;
        }
    }

    oserr = __CopyAppendBytes(context, packet, source, tailBytes, &plan, slots);
    if (oserr != OS_EOK) {
        goto cleanup;
    }

    __PublishAppend(context, packet, tailBytes, &plan, slots);
    NetPacketCountCopy(context, length);
    return OS_EOK;

cleanup:
    ERROR("NET-PACKET: appending %u bytes to a packet failed: %u", length, oserr);
    __DropBlocks(context, slots, taken);
    return oserr;
}

oserr_t
NetPacketAppendCopy(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef,
    _In_ const void*           data,
    _In_ uint32_t              length)
{
    __CopySource_t source = { .Raw = data };
    NetPacket_t*   packet;
    oserr_t        oserr;

    oserr = NetPacketResolveInState(context, packetRef, NET_PACKET_BUILDING, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (length != 0 && (data == NULL || NetPacketOverlapsPools(context, data, length))) {
        return OS_EINVALPARAMS;
    }

    return __AppendFrom(context, packet, &source, length);
}

// Tries to put prepended bytes into the headroom in front of the first slice.
// That needs storage the packet may still change, the slice has to start at
// the first initialized byte, and the headroom has to hold all the bytes.
// placedOut tells if the bytes were placed. If they were not, nothing changed.
static oserr_t
__PrependIntoHeadroom(
    _In_  NetPacketContext_t* context,
    _In_  NetPacket_t*        packet,
    _In_  const void*         data,
    _In_  uint32_t            length,
    _Out_ bool*               placedOut)
{
    NetPacketSlice_t* first;
    NetStorage_t*     storage;
    oserr_t           oserr;

    // Initially assume the bytes cannot be placed into the headroom.
    *placedOut = false;

    if (packet->SliceCount == 0) {
        return OS_EOK;
    }

    first = &packet->Slices[0];
    oserr = NetPacketResolveSlice(context, first, &storage);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (!NetStorageIsPrivateWritable(storage) ||
        first->Offset != storage->InitStart || storage->InitStart < length) {
        return OS_EOK;
    }

    memcpy(storage->Data + first->Offset - length, data, length);
    storage->InitStart -= length;
    first->Offset -= length;
    first->Length += length;

    *placedOut = true;
    return OS_EOK;
}

// Chooses the block for a prepend that needs a new first slice. endOut is the
// block offset where the prepended bytes end. The bytes end where the
// requested headroom ends, so the part of the headroom they do not use stays
// free in front of them for later prepends.
//
// NetPacketCreateWithClass keeps the headroom below the largest block size. A
// block that holds the headroom therefore always exists, and no block holds
// end only when the bytes alone are larger than every block.
//
// Returns OS_EBUFFER if no block is large enough, or OS_EBUSY if the packet
// class may not take a block of any block pool that is large enough.
static oserr_t
__SelectPrependBlock(
    _In_  NetPacketContext_t* context,
    _In_  const NetPacket_t*  packet,
    _In_  uint32_t            length,
    _Out_ uint32_t*           blockPoolOut,
    _Out_ uint32_t*           endOut)
{
    uint32_t end = packet->Headroom > length ? packet->Headroom : length;
    uint32_t blockPool;

    blockPool = NetStorageSelectBlockPool(context, end);
    if (blockPool == NET_SLOT_NONE) {
        return OS_EBUFFER;
    }

    // A block pool with smaller blocks can be used up while one with larger
    // blocks still has a block. Walk up from the block pool with the smallest
    // blocks that fit and stop at the first one the packet class may still
    // take a block from.
    for (; blockPool < context->Config.BlockPoolCount; blockPool++) {
        if (NetStorageGetAvailableBlocks(context, blockPool, packet->Class) != 0) {
            *blockPoolOut = blockPool;
            *endOut = end;
            return OS_EOK;
        }
    }
    return OS_EBUSY;
}

// Puts prepended bytes into a new block and makes that block the first slice
// of the packet. Everything is checked before the block is taken, so a failure
// leaves the packet as it was.
static oserr_t
__PrependNewBlock(
    _In_ NetPacketContext_t* context,
    _In_ NetPacket_t*        packet,
    _In_ const void*         data,
    _In_ uint32_t            length)
{
    NetStorage_t* storage;
    uint32_t      blockPool;
    uint32_t      end;
    uint32_t      slot;
    oserr_t       oserr;

    if (packet->SliceCount >= NET_PACKET_MAX_SLICES) {
        return OS_EBUFFER;
    }

    oserr = __SelectPrependBlock(context, packet, length, &blockPool, &end);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetStorageTakeBlock(context, blockPool, packet->Class, &slot);
    if (oserr != OS_EOK) {
        return oserr;
    }

    storage = &context->Storage[slot];
    memcpy(storage->Data + (end - length), data, length);
    storage->InitStart = end - length;
    storage->InitEnd = end;
    storage->References = 1;

    memmove(&packet->Slices[1], &packet->Slices[0], packet->SliceCount * sizeof(NetPacketSlice_t));
    packet->Slices[0].Storage = slot;
    packet->Slices[0].Generation = storage->Generation;
    packet->Slices[0].Offset = end - length;
    packet->Slices[0].Length = length;
    packet->SliceCount++;
    return OS_EOK;
}

oserr_t
NetPacketPrependCopy(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef,
    _In_ const void*           data,
    _In_ uint32_t              length)
{
    NetPacket_t* packet;
    bool         placed;
    oserr_t      oserr;

    oserr = NetPacketResolveInState(context, packetRef, NET_PACKET_BUILDING, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (length == 0) {
        return OS_EOK;
    }

    if (data == NULL || NetPacketOverlapsPools(context, data, length)) {
        return OS_EINVALPARAMS;
    }

    oserr = __CheckGrowth(context, packet, length);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // First choice is the headroom in front of the first slice, which needs no
    // new block. Otherwise the bytes go into a new first slice.
    oserr = __PrependIntoHeadroom(context, packet, data, length, &placed);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (!placed) {
        oserr = __PrependNewBlock(context, packet, data, length);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    packet->Length += length;
    NetPacketCountCopy(context, length);
    return OS_EOK;
}

oserr_t
NetPacketAppendRange(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef,
    _In_ const NetPacketRef_t* sourceRef,
    _In_ uint32_t              offset,
    _In_ uint32_t              length)
{
    NetPacketSlice_t slices[NET_PACKET_MAX_SLICES];
    NetPacket_t*     packet;
    NetPacket_t*     source;
    uint32_t         count;
    oserr_t          oserr;

    oserr = NetPacketResolveInState(context, packetRef, NET_PACKET_BUILDING, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetPacketResolveInState(context, sourceRef, NET_PACKET_SEALED, &source);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (!NetRangeFits(source->Length, offset, length)) {
        return OS_EBUFFER;
    }

    if (length == 0) {
        return OS_EOK;
    }

    count = NetPacketExtractSlices(source, offset, length, slices);
    if (packet->SliceCount + count > NET_PACKET_MAX_SLICES) {
        return OS_EBUFFER;
    }

    oserr = __CheckGrowth(context, packet, length);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetPacketCheckReferences(context, slices, count);
    if (oserr != OS_EOK) {
        return oserr;
    }

    NetPacketAddReferences(context, slices, count);
    memcpy(&packet->Slices[packet->SliceCount], slices, count * sizeof(NetPacketSlice_t));
    packet->SliceCount += count;
    packet->Length += length;
    return OS_EOK;
}

oserr_t
NetPacketWrite(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef,
    _In_ uint32_t              offset,
    _In_ const void*           data,
    _In_ uint32_t              length)
{
    NetPacketSlice_t slices[NET_PACKET_MAX_SLICES];
    NetPacket_t*     packet;
    NetStorage_t*    storages[NET_PACKET_MAX_SLICES];
    const uint8_t*   in = data;
    uint32_t         count;
    uint32_t         i;
    oserr_t          oserr;

    oserr = NetPacketResolveInState(context, packetRef, NET_PACKET_BUILDING, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (!NetRangeFits(packet->Length, offset, length)) {
        return OS_EBUFFER;
    }

    if (length == 0) {
        return OS_EOK;
    }

    if (data == NULL || NetPacketOverlapsPools(context, data, length)) {
        return OS_EINVALPARAMS;
    }

    // Every affected block is checked before the first byte is written.
    count = NetPacketExtractSlices(packet, offset, length, slices);
    for (i = 0; i < count; i++) {
        oserr = NetPacketResolveSlice(context, &slices[i], &storages[i]);
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (!NetStorageIsPrivateWritable(storages[i])) {
            return OS_EPERMISSIONS;
        }
    }

    for (i = 0; i < count; i++) {
        memcpy(storages[i]->Data + slices[i].Offset, in, slices[i].Length);
        in += slices[i].Length;
    }
    NetPacketCountCopy(context, length);
    return OS_EOK;
}

oserr_t
NetPacketSeal(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef)
{
    NetPacket_t* packet;
    uint32_t     i;
    oserr_t      oserr;

    oserr = NetPacketResolveInState(context, packetRef, NET_PACKET_BUILDING, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetPacketValidate(context, packetRef);
    if (oserr != OS_EOK) {
        NetPacketFault(context, "seal");
        return oserr;
    }

    // From here on no path can write to this storage. The validation above
    // found every slice on active storage. Storage that is shared with other
    // packets is already READ_ONLY, so this only changes the blocks that the
    // packet took itself.
    for (i = 0; i < packet->SliceCount; i++) {
        context->Storage[packet->Slices[i].Storage].State = NET_STORAGE_READ_ONLY;
    }
    packet->State = NET_PACKET_SEALED;
    return OS_EOK;
}

oserr_t
NetPacketCopyRange(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* sourceRef,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _In_  uint32_t              headroom,
    _Out_ NetPacketRef_t*       packetOut)
{
    __CopySource_t source = { .Offset = offset };
    NetPacketRef_t ref = NET_PACKET_REF_INVALID;
    NetPacket_t*   sourcePacket;
    NetPacket_t*   packet;
    oserr_t        oserr;

    if (packetOut == NULL || NetPacketRefIsValid(packetOut)) {
        return OS_EINVALPARAMS;
    }

    oserr = NetPacketResolveInState(context, sourceRef, NET_PACKET_SEALED, &sourcePacket);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (!NetRangeFits(sourcePacket->Length, offset, length)) {
        return OS_EBUFFER;
    }

    oserr = NetPacketCreateWithClass(context, sourcePacket->Class, headroom, &ref);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetPacketResolve(context, &ref, &packet);
    if (oserr != OS_EOK) {
        ERROR("NET-PACKET: a new builder could not be resolved: %u", oserr);
        return oserr;
    }

    source.Packet = sourcePacket;
    oserr = __AppendFrom(context, packet, &source, length);
    if (oserr != OS_EOK) {
        // The new builder holds nothing yet, so releasing it undoes the call.
        NetPacketDiscard(context, &ref, "NET-PACKET", "the builder of a failed copy");
        return oserr;
    }

    NetPacketCopyOrigin(&packet->Metadata, &sourcePacket->Metadata);

    *packetOut = ref;
    return OS_EOK;
}
