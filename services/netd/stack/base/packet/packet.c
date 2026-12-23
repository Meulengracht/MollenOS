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
 * Packet descriptors: resolving references, handing out and freeing
 * descriptors, reading bytes, importing external storage, cloning and
 * releasing.
 */

#include "packet-private.h"
#include <ddk/utils.h>
#include <string.h>

oserr_t
NetPacketResolve(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* ref,
    _Out_ NetPacket_t**         packetOut)
{
    NetPacket_t* packet;

    if (context == NULL || ref == NULL || ref->Context != context->Id ||
        !NetSlotIsInRange(ref->Slot, ref->Generation, context->Config.MaxPackets)) {
        return OS_EINVALPARAMS;
    }

    packet = &context->Packets[ref->Slot];
    if (packet->Generation != ref->Generation ||
        (packet->State != NET_PACKET_BUILDING && packet->State != NET_PACKET_FRAME_OPEN &&
         packet->State != NET_PACKET_SEALED)) {
        return OS_ENOENT;
    }
    *packetOut = packet;
    return OS_EOK;
}

// Looks up the storage of a slice without treating a mismatch as a fault.
static NetStorage_t*
__LookupStorage(
    _In_ NetPacketContext_t*     context,
    _In_ const NetPacketSlice_t* slice)
{
    NetStorage_t* storage;

    if (!NetSlotIsInRange(slice->Storage, slice->Generation, context->StorageCount)) {
        return NULL;
    }
    storage = &context->Storage[slice->Storage];
    if (!NetStorageIsActive(storage) || storage->Generation != slice->Generation) {
        return NULL;
    }
    return storage;
}

oserr_t
NetPacketResolveSlice(
    _In_  NetPacketContext_t*     context,
    _In_  const NetPacketSlice_t* slice,
    _Out_ NetStorage_t**          storageOut)
{
    NetStorage_t* storage = __LookupStorage(context, slice);
    if (storage == NULL) {
        NetPacketFault(context, "resolve slice");
        return OS_EUNKNOWN;
    }
    *storageOut = storage;
    return OS_EOK;
}

// Tells if a descriptor can be handed out to a packet class. Control packets
// are limited to their own descriptors. Data packets are limited to the others,
// so the control descriptors stay free however many data packets exist.
static bool
__HasDescriptor(
    _In_ NetPacketContext_t* context,
    _In_ enum NetPacketClass packetClass)
{
    uint32_t controlInUse = context->Stats.ControlPacketsInUse;

    if (packetClass == NET_PACKET_CLASS_CONTROL) {
        return controlInUse < context->Config.ControlPackets;
    }
    return context->Stats.PacketsInUse - controlInUse <
           context->Config.MaxPackets - context->Config.ControlPackets;
}

oserr_t
NetPacketAllocate(
    _In_  NetPacketContext_t* context,
    _In_  enum NetPacketState state,
    _In_  enum NetPacketClass packetClass,
    _Out_ NetPacket_t**       packetOut,
    _Out_ NetPacketRef_t*     refOut)
{
    NetPacket_t* packet;
    uint32_t     slot;

    if (context->Faulted) {
        return OS_EUNKNOWN;
    }
    if (!__HasDescriptor(context, packetClass) || !NetSlotFreeListTake(&context->FreePackets, &slot)) {
        return OS_EBUSY;
    }

    packet = &context->Packets[slot];
    packet->State = state;
    packet->Class = packetClass;
    packet->Length = 0;
    packet->Headroom = 0;
    packet->SliceCount = 0;
    memset(&packet->Metadata, 0, sizeof(NetPacketMetadata_t));
    context->Stats.PacketsInUse++;
    if (packetClass == NET_PACKET_CLASS_CONTROL) {
        context->Stats.ControlPacketsInUse++;
    }

    refOut->Context = context->Id;
    refOut->Slot = slot;
    refOut->Generation = packet->Generation;
    *packetOut = packet;
    return OS_EOK;
}

// Returns a descriptor with no slices to the free list, or retires it when its
// generation is used up.
static void
__FreePacket(
    _In_ NetPacketContext_t* context,
    _In_ NetPacket_t*        packet)
{
    uint32_t slot = (uint32_t)(packet - context->Packets);

    context->Stats.PacketsInUse--;
    if (packet->Class == NET_PACKET_CLASS_CONTROL) {
        context->Stats.ControlPacketsInUse--;
    }
    packet->Class = NET_PACKET_CLASS_DATA;
    packet->Length = 0;
    packet->SliceCount = 0;
    // A descriptor that ran out of generations stays off the free list, which
    // the list logs.
    if (!NetSlotFreeListRelease(&context->FreePackets, slot, &packet->Generation)) {
        packet->State = NET_PACKET_RETIRED;
        return;
    }
    packet->State = NET_PACKET_FREE;
}

static bool
__RangesOverlap(
    _In_ const void* a,
    _In_ size_t      aLength,
    _In_ const void* b,
    _In_ size_t      bLength)
{
    uintptr_t aStart = (uintptr_t)a;
    uintptr_t bStart = (uintptr_t)b;

    return aLength != 0 && bLength != 0 &&
           aStart < bStart + bLength && bStart < aStart + aLength;
}

bool
NetPacketOverlapsPools(
    _In_ NetPacketContext_t* context,
    _In_ const void*         data,
    _In_ size_t              length)
{
    uint32_t i;

    for (i = 0; i < context->Config.BlockPoolCount; i++) {
        size_t arenaSize = (size_t)context->Config.BlockPools[i].BlockSize *
                           context->Config.BlockPools[i].BlockCount;
        if (__RangesOverlap(data, length, context->Arena[i], arenaSize)) {
            return true;
        }
    }
    return false;
}

// Counts how many slices of a list use the same storage lifetime as slice index.
static uint32_t
__CountStorageUses(
    _In_ const NetPacketSlice_t* slices,
    _In_ uint32_t                count,
    _In_ uint32_t                index)
{
    uint32_t uses = 0;
    uint32_t i;

    for (i = 0; i < count; i++) {
        if (slices[i].Storage == slices[index].Storage &&
            slices[i].Generation == slices[index].Generation) {
            uses++;
        }
    }
    return uses;
}

// Tells if no earlier slice of the list uses the same storage lifetime.
static bool
__IsFirstUse(
    _In_ const NetPacketSlice_t* slices,
    _In_ uint32_t                index)
{
    uint32_t i;

    for (i = 0; i < index; i++) {
        if (slices[i].Storage == slices[index].Storage &&
            slices[i].Generation == slices[index].Generation) {
            return false;
        }
    }
    return true;
}

oserr_t
NetPacketCheckReferences(
    _In_ NetPacketContext_t*     context,
    _In_ const NetPacketSlice_t* slices,
    _In_ uint32_t                count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        NetStorage_t* storage;
        uint32_t      uses = __CountStorageUses(slices, count, i);
        oserr_t       oserr = NetPacketResolveSlice(context, &slices[i], &storage);
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (storage->References > UINT32_MAX - uses) {
            ERROR("NET-PACKET: reference count of storage %u is exhausted", slices[i].Storage);
            return OS_EOVERFLOW;
        }
    }
    return OS_EOK;
}

void
NetPacketAddReferences(
    _In_ NetPacketContext_t*     context,
    _In_ const NetPacketSlice_t* slices,
    _In_ uint32_t                count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        context->Storage[slices[i].Storage].References++;
    }
}

uint32_t
NetPacketExtractSlices(
    _In_  const NetPacket_t* packet,
    _In_  uint32_t           offset,
    _In_  uint32_t           length,
    _Out_ NetPacketSlice_t*  slices)
{
    uint32_t position = 0;
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < packet->SliceCount && length != 0; i++) {
        const NetPacketSlice_t* slice = &packet->Slices[i];
        uint32_t                sliceEnd = position + slice->Length;
        uint32_t                skip;
        uint32_t                take;

        if (sliceEnd <= offset) {
            position = sliceEnd;
            continue;
        }

        skip = offset > position ? offset - position : 0;
        take = slice->Length - skip;
        if (take > length) {
            take = length;
        }

        slices[count] = *slice;
        slices[count].Offset += skip;
        slices[count].Length = take;
        count++;

        length -= take;
        offset += take;
        position = sliceEnd;
    }
    return count;
}

oserr_t
NetPacketSpanAt(
    _In_    NetPacketContext_t*   context,
    _In_    const NetPacket_t*    packet,
    _In_    uint32_t              offset,
    _In_    uint32_t              limit,
    _InOut_ NetPacketSliceHint_t* hint,
    _Out_   const uint8_t**       dataOut,
    _Out_   uint32_t*             lengthOut)
{
    uint32_t position = 0;
    uint32_t i = 0;

    if (offset >= limit || limit > packet->Length) {
        return OS_EBUFFER;
    }

    // A hint is only useful if it starts at or before the wanted offset.
    if (hint != NULL && hint->Index < packet->SliceCount && hint->Start <= offset) {
        i = hint->Index;
        position = hint->Start;
    }

    for (; i < packet->SliceCount; i++) {
        const NetPacketSlice_t* slice = &packet->Slices[i];
        NetStorage_t*           storage;
        uint32_t                within;
        uint32_t                take;
        oserr_t                 oserr;

        if (offset - position >= slice->Length) {
            position += slice->Length;
            continue;
        }

        oserr = NetPacketResolveSlice(context, slice, &storage);
        if (oserr != OS_EOK) {
            return oserr;
        }

        within = offset - position;
        take = slice->Length - within;
        if (take > limit - offset) {
            take = limit - offset;
        }
        *dataOut = storage->Data + slice->Offset + within;
        *lengthOut = take;
        if (hint != NULL) {
            hint->Index = i;
            hint->Start = position;
        }
        return OS_EOK;
    }

    // The slice lengths did not add up to the packet length.
    NetPacketFault(context, "span lookup");
    return OS_EUNKNOWN;
}

oserr_t
NetPacketCopyOut(
    _In_  NetPacketContext_t* context,
    _In_  const NetPacket_t*  packet,
    _In_  uint32_t            offset,
    _In_  uint32_t            length,
    _Out_ void*               destination)
{
    NetPacketSliceHint_t hint = { 0, 0 };
    uint8_t*             out = destination;
    uint32_t             end = offset + length;

    while (offset < end) {
        const uint8_t* data;
        uint32_t       span;
        oserr_t        oserr = NetPacketSpanAt(context, packet, offset, end, &hint, &data, &span);
        if (oserr != OS_EOK) {
            return oserr;
        }
        memcpy(out, data, span);
        out += span;
        offset += span;
    }
    return OS_EOK;
}

oserr_t
NetPacketImport(
    _In_  NetPacketContext_t* context,
    _In_  const void*         data,
    _In_  uint32_t            length,
    _In_  uint64_t            returnKey,
    _Out_ NetPacketRef_t*     packetOut)
{
    NetPacketRef_t ref;
    NetPacket_t*   packet;
    uint32_t       slot;
    oserr_t        oserr;

    if (context == NULL || packetOut == NULL || NetPacketRefIsValid(packetOut) ||
        data == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }
    if (length > context->Config.MaxPacketBytes) {
        return OS_EBUFFER;
    }

    // The descriptor is taken first. Importing only changes the external
    // record after that, so a later failure never has to return a buffer.
    oserr = NetPacketAllocate(context, NET_PACKET_SEALED, NET_PACKET_CLASS_DATA, &packet, &ref);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetStorageTakeExternal(context, data, length, returnKey, &slot);
    if (oserr != OS_EOK) {
        __FreePacket(context, packet);
        return oserr;
    }

    context->Storage[slot].References = 1;
    packet->Length = length;
    packet->SliceCount = 1;
    packet->Slices[0].Storage = slot;
    packet->Slices[0].Generation = context->Storage[slot].Generation;
    packet->Slices[0].Offset = 0;
    packet->Slices[0].Length = length;
    *packetOut = ref;
    return OS_EOK;
}

oserr_t
NetPacketValidate(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef)
{
    NetPacket_t* packet;
    uint64_t     total = 0;
    uint32_t     i;
    oserr_t      oserr;

    oserr = NetPacketResolve(context, packetRef, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Every broken rule is logged with the packet and the slice, because the
    // caller only learns that the packet is inconsistent.
    if (packet->SliceCount > NET_PACKET_MAX_SLICES) {
        ERROR("NET-PACKET: packet %u has %u slices, more than the %u it can hold",
              packetRef->Slot, packet->SliceCount, NET_PACKET_MAX_SLICES);
        return OS_EUNKNOWN;
    }
    if ((packet->SliceCount == 0) != (packet->Length == 0)) {
        ERROR("NET-PACKET: packet %u has %u slices but a length of %u",
              packetRef->Slot, packet->SliceCount, packet->Length);
        return OS_EUNKNOWN;
    }

    for (i = 0; i < packet->SliceCount; i++) {
        const NetPacketSlice_t* slice = &packet->Slices[i];
        NetStorage_t*           storage = __LookupStorage(context, slice);

        if (storage == NULL) {
            ERROR("NET-PACKET: slice %u of packet %u names storage %u, which is free or has another generation",
                  i, packetRef->Slot, slice->Storage);
            return OS_EUNKNOWN;
        }
        if (slice->Length == 0) {
            ERROR("NET-PACKET: slice %u of packet %u is empty", i, packetRef->Slot);
            return OS_EUNKNOWN;
        }
        // The slice must be inside the initialized bytes of its storage.
        if (slice->Offset < storage->InitStart || slice->Offset > storage->InitEnd ||
            slice->Length > storage->InitEnd - slice->Offset ||
            storage->InitEnd > storage->Capacity) {
            ERROR("NET-PACKET: slice %u of packet %u is outside the written bytes of storage %u",
                  i, packetRef->Slot, slice->Storage);
            return OS_EUNKNOWN;
        }
        if (storage->References < __CountStorageUses(packet->Slices, packet->SliceCount, i)) {
            ERROR("NET-PACKET: storage %u has fewer references than packet %u has slices of it",
                  slice->Storage, packetRef->Slot);
            return OS_EUNKNOWN;
        }
        total += slice->Length;
    }

    if (total != packet->Length) {
        ERROR("NET-PACKET: the slices of packet %u hold %llu bytes but its length is %u",
              packetRef->Slot, (unsigned long long)total, packet->Length);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
NetPacketCloneRange(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* sourceRef,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _Out_ NetPacketRef_t*       packetOut)
{
    NetPacketSlice_t slices[NET_PACKET_MAX_SLICES];
    NetPacketRef_t   ref;
    NetPacket_t*     source;
    NetPacket_t*     packet;
    uint32_t         count;
    oserr_t          oserr;

    if (packetOut == NULL || NetPacketRefIsValid(packetOut)) {
        return OS_EINVALPARAMS;
    }
    oserr = NetPacketResolveInState(context, sourceRef, NET_PACKET_SEALED, &source);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (!NetRangeFits(source->Length, offset, length)) {
        return OS_EBUFFER;
    }

    count = NetPacketExtractSlices(source, offset, length, slices);
    oserr = NetPacketCheckReferences(context, slices, count);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = NetPacketAllocate(context, NET_PACKET_SEALED, source->Class, &packet, &ref);
    if (oserr != OS_EOK) {
        return oserr;
    }

    NetPacketAddReferences(context, slices, count);
    memcpy(packet->Slices, slices, count * sizeof(NetPacketSlice_t));
    packet->SliceCount = count;
    packet->Length = length;
    if (offset == 0 && length == source->Length) {
        packet->Metadata = source->Metadata;
    } else {
        NetPacketCopyOrigin(&packet->Metadata, &source->Metadata);
    }
    *packetOut = ref;
    return OS_EOK;
}

// Validates that [offset, offset + length) of sourceRef is a readable range of
// a sealed packet whose slices are intact and do not overlap [destination,
// destination + destinationLength). Faults context if the slice lengths do not
// match the packet length.
static oserr_t
__CheckCopySource(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* sourceRef,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _In_  const void*           destination,
    _In_  size_t                destinationLength,
    _Out_ NetPacket_t**         sourceOut)
{
    NetPacket_t* source;
    uint64_t     total = 0;
    uint32_t     i;
    oserr_t      oserr;

    oserr = NetPacketResolveInState(context, sourceRef, NET_PACKET_SEALED, &source);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (!NetRangeFits(source->Length, offset, length)) {
        return OS_EBUFFER;
    }
    if (length == 0) {
        *sourceOut = source;
        return OS_EOK;
    }
    if (destination == NULL || destinationLength == 0 ||
        (uintptr_t)destination > UINTPTR_MAX - destinationLength) {
        return OS_EINVALPARAMS;
    }

    // The destination may not be packet memory, or the copy would read bytes
    // it has already changed. Checking the slice sum here guarantees a later
    // span walk over [offset, offset + length) cannot run out of slices.
    for (i = 0; i < source->SliceCount; i++) {
        NetStorage_t* storage;
        oserr = NetPacketResolveSlice(context, &source->Slices[i], &storage);
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (__RangesOverlap(destination, destinationLength, storage->Data, storage->Capacity)) {
            return OS_EINVALPARAMS;
        }
        total += source->Slices[i].Length;
    }
    if (total != source->Length) {
        NetPacketFault(context, "span lookup");
        return OS_EUNKNOWN;
    }

    *sourceOut = source;
    return OS_EOK;
}

oserr_t
NetPacketCheckCopy(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* sourceRef,
    _In_ uint32_t              offset,
    _In_ uint32_t              length,
    _In_ const void*           destination,
    _In_ size_t                destinationLength)
{
    NetPacket_t* source;

    return __CheckCopySource(
        context,
        sourceRef,
        offset,
        length,
        destination,
        destinationLength,
        &source
    );
}

oserr_t
NetPacketCopyTo(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* sourceRef,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _Out_ void*                 destination,
    _In_  size_t                capacity)
{
    NetPacket_t* source;
    oserr_t      oserr;

    if (capacity < length) {
        oserr = NetPacketResolveInState(context, sourceRef, NET_PACKET_SEALED, &source);
        if (oserr != OS_EOK) {
            return oserr;
        }
        return OS_EBUFFER;
    }

    oserr = __CheckCopySource(
        context,
        sourceRef,
        offset,
        length,
        destination,
        length,
        &source
    );
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (length == 0) {
        return OS_EOK;
    }

    oserr = NetPacketCopyOut(context, source, offset, length, destination);
    if (oserr != OS_EOK) {
        return oserr;
    }
    NetPacketCountCopy(context, length);
    return OS_EOK;
}

oserr_t
NetPacketRelease(
    _In_    NetPacketContext_t* context,
    _InOut_ NetPacketRef_t*     packetRef)
{
    NetPacket_t* packet;
    uint32_t     i;
    oserr_t      oserr;

    if (packetRef == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr = NetPacketResolve(context, packetRef, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Check every slice and its count before changing anything. Slices that
    // share a storage record are combined, because the count must cover all.
    for (i = 0; i < packet->SliceCount; i++) {
        NetStorage_t* storage;
        oserr = NetPacketResolveSlice(context, &packet->Slices[i], &storage);
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (storage->References < __CountStorageUses(packet->Slices, packet->SliceCount, i)) {
            NetPacketFault(context, "release");
            return OS_EUNKNOWN;
        }
    }

    for (i = 0; i < packet->SliceCount; i++) {
        if (__IsFirstUse(packet->Slices, i)) {
            uint32_t uses = __CountStorageUses(packet->Slices, packet->SliceCount, i);
            NetStorageDrop(context, &context->Storage[packet->Slices[i].Storage],
                           packet->Slices[i].Storage, uses);
        }
    }

    __FreePacket(context, packet);
    *packetRef = NET_PACKET_REF_INVALID;
    return OS_EOK;
}

void
NetPacketDiscard(
    _In_    NetPacketContext_t* context,
    _InOut_ NetPacketRef_t*     packetRef,
    _In_    const char*         logTag,
    _In_    const char*         what)
{
    oserr_t oserr = NetPacketRelease(context, packetRef);
    if (oserr != OS_EOK) {
        ERROR("%s: releasing %s failed: %u", logTag, what, oserr);
    }
}
