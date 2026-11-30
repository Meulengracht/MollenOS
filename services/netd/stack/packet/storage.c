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
 * Fixed storage pools, external storage records and deferred storage returns.
 *
 * Internal storage is carved out of one arena per block pool when the context
 * is created, so normal packet processing never calls the allocator. A record
 * moves through these states:
 *
 * Internal blocks:
 *   FREE -> WRITABLE                 taken for a packet that is being built
 *   WRITABLE -> READ_ONLY            the packet was sealed
 *   WRITABLE or READ_ONLY -> FREE    the last slice was dropped
 *
 * External storage:
 *   FREE -> READ_ONLY                imported
 *   READ_ONLY -> RETURN_PENDING      the last slice was dropped
 *   RETURN_PENDING -> RETURNING      handed out by NetStorageNextReturn
 *   RETURNING -> FREE                the backend took the memory back
 *   RETURNING -> RETURN_PENDING      the backend failed for now, retry later
 *   RETURNING -> RETURN_FAILED       the backend failed for good
 *
 * A record that runs out of generations is RETIRED instead of FREE and never
 * leaves that state.
 */

#include "packet-private.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

// Allocates the arena of one block pool and puts its blocks on the free list of
// that block pool. firstSlot is the storage slot of the first block.
static oserr_t
__SetupBlockPool(
    _In_ NetPacketContext_t* context,
    _In_ uint32_t            blockPool,
    _In_ uint32_t            firstSlot)
{
    const NetStorageBlockPoolConfig_t* config = &context->Config.BlockPools[blockPool];
    uint64_t                           arenaSize = (uint64_t)config->BlockSize * config->BlockCount;
    uint32_t                           slot = firstSlot;
    uint32_t                           block;

    if (arenaSize > SIZE_MAX) {
        ERROR("NET-STORAGE: the arena of %u blocks of %u bytes is too large",
              config->BlockCount, config->BlockSize);
        return OS_EOVERFLOW;
    }

    // Zeroed, so that a defect which exposes reserved bytes cannot leak
    // data from an earlier use of the process heap.
    context->Arena[blockPool] = calloc(1, (size_t)arenaSize);
    if (context->Arena[blockPool] == NULL) {
        ERROR("NET-STORAGE: failed to allocate the %u byte storage arena", config->BlockSize);
        return OS_EOOM;
    }

    context->FirstBlock[blockPool] = firstSlot;
    for (block = 0; block < config->BlockCount; block++, slot++) {
        NetStorage_t* storage = &context->Storage[slot];
        storage->Generation = NET_SLOT_FIRST_GENERATION;
        storage->Data = context->Arena[blockPool] + (size_t)block * config->BlockSize;
        storage->Capacity = config->BlockSize;
        storage->BlockPool = blockPool;
        NetSlotFreeListPut(&context->FreeBlocks[blockPool], slot);
    }
    return OS_EOK;
}

// Puts the external records on their free list and starts with an empty return
// list. The records use the storage slots behind the internal blocks, starting
// at firstSlot.
static void
__SetupExternalRecords(
    _In_ NetPacketContext_t* context,
    _In_ uint32_t            firstSlot)
{
    uint32_t slot = firstSlot;
    uint32_t i;

    context->FirstExternal = firstSlot;
    NET_SLOT_FREE_LIST_INIT(&context->FreeExternals, "external storage record", context->Storage, NextFree);
    for (i = 0; i < context->Config.MaxExternal; i++, slot++) {
        NetStorage_t* storage = &context->Storage[slot];
        storage->Generation = NET_SLOT_FIRST_GENERATION;
        storage->External = true;
        NetSlotFreeListPut(&context->FreeExternals, slot);
    }
    NetIndexListInit(&context->Returns);
}

oserr_t
NetStorageInit(
    _In_ NetPacketContext_t* context)
{
    const NetPacketConfig_t* config = &context->Config;
    uint64_t                 total = config->MaxExternal;
    uint32_t                 slot = 0;
    uint32_t                 i;
    oserr_t                  oserr;

    // One record per internal block and per external record. NET_SLOT_NONE
    // must stay free to end the lists.
    for (i = 0; i < config->BlockPoolCount; i++) {
        total += config->BlockPools[i].BlockCount;
    }
    if (total >= NET_SLOT_NONE) {
        ERROR("NET-STORAGE: %llu storage records are more than a context can hold",
              (unsigned long long)total);
        return OS_EOVERFLOW;
    }

    context->Storage = calloc((size_t)total, sizeof(NetStorage_t));
    if (context->Storage == NULL) {
        ERROR("NET-STORAGE: failed to allocate %llu storage records", (unsigned long long)total);
        return OS_EOOM;
    }
    context->StorageCount = (uint32_t)total;

    // The links of the return list are allocated now, so that queueing a
    // record for its return can never fail later.
    context->ReturnLinks = calloc((size_t)total, sizeof(NetIndexLink_t));
    if (context->ReturnLinks == NULL) {
        ERROR("NET-STORAGE: failed to allocate %llu return list links", (unsigned long long)total);
        return OS_EOOM;
    }

    // The free lists of all block pools share the storage array. A block is
    // only ever on the list of its own block pool.
    for (i = 0; i < NET_STORAGE_MAX_BLOCK_POOLS; i++) {
        NET_SLOT_FREE_LIST_INIT(&context->FreeBlocks[i], "storage block", context->Storage, NextFree);
    }
    for (i = 0; i < config->BlockPoolCount; i++) {
        oserr = __SetupBlockPool(context, i, slot);
        if (oserr != OS_EOK) {
            return oserr;
        }
        slot += config->BlockPools[i].BlockCount;
    }

    __SetupExternalRecords(context, slot);
    return OS_EOK;
}

void
NetStorageDestroy(
    _In_ NetPacketContext_t* context)
{
    uint32_t i;

    for (i = 0; i < NET_STORAGE_MAX_BLOCK_POOLS; i++) {
        free(context->Arena[i]);
        context->Arena[i] = NULL;
    }
    free(context->ReturnLinks);
    context->ReturnLinks = NULL;
    free(context->Storage);
    context->Storage = NULL;
}

uint32_t
NetStorageSelectBlockPool(
    _In_ NetPacketContext_t* context,
    _In_ uint32_t            minBytes)
{
    uint32_t i;

    for (i = 0; i < context->Config.BlockPoolCount; i++) {
        if (context->Config.BlockPools[i].BlockSize >= minBytes) {
            return i;
        }
    }
    return NET_SLOT_NONE;
}

uint32_t
NetStorageGetAvailableBlocks(
    _In_ NetPacketContext_t* context,
    _In_ uint32_t            blockPool,
    _In_ enum NetPacketClass packetClass)
{
    uint32_t freeBlocks = context->FreeBlocks[blockPool].Count;
    uint32_t controlLeft = context->Config.ControlBlocks[blockPool] -
                           context->ControlBlocksInUse[blockPool];

    if (packetClass == NET_PACKET_CLASS_CONTROL) {
        return freeBlocks < controlLeft ? freeBlocks : controlLeft;
    }
    return freeBlocks > controlLeft ? freeBlocks - controlLeft : 0;
}

oserr_t
NetStorageTakeBlock(
    _In_  NetPacketContext_t* context,
    _In_  uint32_t            blockPool,
    _In_  enum NetPacketClass packetClass,
    _Out_ uint32_t*           slotOut)
{
    NetStorage_t* storage;
    uint32_t      slot;

    // The caller reserved the block, so a missing one is a fault of the core.
    if (NetStorageGetAvailableBlocks(context, blockPool, packetClass) == 0 ||
        !NetSlotFreeListTake(&context->FreeBlocks[blockPool], &slot)) {
        NetPacketFault(context, "take block");
        return OS_EUNKNOWN;
    }

    storage = &context->Storage[slot];
    storage->State = NET_STORAGE_WRITABLE;
    storage->References = 0;
    storage->InitStart = 0;
    storage->InitEnd = 0;
    storage->Control = packetClass == NET_PACKET_CLASS_CONTROL;
    if (storage->Control) {
        context->ControlBlocksInUse[blockPool]++;
    }

    context->Stats.InternalBlocksInUse++;
    context->Stats.InternalBytesInUse += storage->Capacity;
    context->Stats.BlockAllocations++;
    *slotOut = slot;
    return OS_EOK;
}

oserr_t
NetStorageTakeExternal(
    _In_  NetPacketContext_t* context,
    _In_  const void*         data,
    _In_  uint32_t            length,
    _In_  uint64_t            returnKey,
    _Out_ uint32_t*           slotOut)
{
    NetStorage_t* storage;
    uint32_t      slot;

    if (!NetSlotFreeListTake(&context->FreeExternals, &slot)) {
        return OS_EBUSY;
    }

    storage = &context->Storage[slot];
    storage->State = NET_STORAGE_READ_ONLY;
    // The memory belongs to the backend. It is only read through this record.
    storage->Data = (uint8_t*)(uintptr_t)data;
    storage->Capacity = length;
    storage->InitStart = 0;
    storage->InitEnd = length;
    storage->References = 0;
    storage->ReturnKey = returnKey;
    storage->RetryAt = 0;
    storage->Attempts = 0;

    context->Stats.ExternalInUse++;
    context->Stats.ExternalImports++;
    *slotOut = slot;
    return OS_EOK;
}

// Puts a storage record that holds nothing any more back on its free list. A
// record that ran out of generations is retired instead and stays off the
// list, which the list logs.
static void
__ReleaseRecord(
    _In_ NetSlotFreeList_t* list,
    _In_ NetStorage_t*      storage,
    _In_ uint32_t           slot)
{
    if (!NetSlotFreeListRelease(list, slot, &storage->Generation)) {
        storage->State = NET_STORAGE_RETIRED;
        return;
    }
    storage->State = NET_STORAGE_FREE;
}

// Puts an internal block whose last slice is gone back in its block pool, or
// retires it when its generation is used up.
static void
__FreeBlock(
    _In_ NetPacketContext_t* context,
    _In_ NetStorage_t*       storage,
    _In_ uint32_t            slot)
{
    context->Stats.InternalBlocksInUse--;
    context->Stats.InternalBytesInUse -= storage->Capacity;
    if (storage->Control) {
        context->ControlBlocksInUse[storage->BlockPool]--;
        storage->Control = false;
    }

    storage->InitStart = 0;
    storage->InitEnd = 0;
    __ReleaseRecord(&context->FreeBlocks[storage->BlockPool], storage, slot);
}

// Marks external storage as RETURN_PENDING and puts it at the end of the
// return list, where NetStorageNextReturn finds it.
static void
__QueueReturn(
    _In_ NetPacketContext_t* context,
    _In_ NetStorage_t*       storage,
    _In_ uint32_t            slot)
{
    storage->State = NET_STORAGE_RETURN_PENDING;
    NetIndexListAppend(&context->Returns, context->ReturnLinks, slot);
}

void
NetStorageDrop(
    _In_ NetPacketContext_t* context,
    _In_ NetStorage_t*       storage,
    _In_ uint32_t            slot,
    _In_ uint32_t            count)
{
    storage->References -= count;
    if (storage->References != 0) {
        return;
    }

    if (!storage->External) {
        __FreeBlock(context, storage, slot);
        return;
    }

    // The last slice is gone, but the backend still has to take the memory
    // back. The list link of the record was allocated at setup, so this
    // cannot run out of room for cleanup.
    storage->RetryAt = 0;
    storage->Attempts = 0;
    __QueueReturn(context, storage, slot);
    context->Stats.ExternalReturnPending++;
}

// Resolves the record named by a return and checks that it was handed out by
// NetStorageNextReturn and that no result was reported for it yet.
static oserr_t
__ResolveReturn(
    _In_  NetPacketContext_t*       context,
    _In_  const NetStorageReturn_t* ret,
    _Out_ NetStorage_t**            storageOut)
{
    NetStorage_t* storage;

    if (ret == NULL) {
        return OS_EINVALPARAMS;
    }
    if (ret->Storage < context->FirstExternal ||
        !NetSlotIsInRange(ret->Storage, ret->Generation, context->StorageCount)) {
        return OS_ENOENT;
    }

    storage = &context->Storage[ret->Storage];
    if (storage->Generation != ret->Generation) {
        return OS_ENOENT;
    }
    // A return that still sits in the return list was never handed out, or a
    // retry was already reported for it. Reporting a result for it is a misuse.
    if (storage->State == NET_STORAGE_RETURN_PENDING) {
        return OS_EINVALPARAMS;
    }
    if (storage->State != NET_STORAGE_RETURNING) {
        return OS_ENOENT;
    }
    *storageOut = storage;
    return OS_EOK;
}

oserr_t
NetStorageNextReturn(
    _In_  NetPacketContext_t* context,
    _In_  uint64_t            now,
    _Out_ NetStorageReturn_t* returnOut)
{
    NetStorage_t* storage;
    uint32_t      slot;

    if (returnOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // Returns that failed before wait for their retry time, so an entry that is
    // due can sit behind one that is not. The list is bounded by the number of
    // external records, and the oldest due entry is taken.
    for (slot = context->Returns.Head; slot != NET_SLOT_NONE; slot = context->ReturnLinks[slot].Next) {
        if (context->Storage[slot].RetryAt <= now) {
            break;
        }
    }
    if (slot == NET_SLOT_NONE) {
        return OS_ENOENT;
    }

    storage = &context->Storage[slot];
    NetIndexListRemove(&context->Returns, context->ReturnLinks, slot);
    storage->State = NET_STORAGE_RETURNING;

    returnOut->Storage = slot;
    returnOut->Generation = storage->Generation;
    returnOut->Key = storage->ReturnKey;
    returnOut->Attempts = storage->Attempts;
    return OS_EOK;
}

oserr_t
NetStorageGetReturnDeadline(
    _In_  NetPacketContext_t* context,
    _Out_ uint64_t*           deadlineOut)
{
    uint32_t slot = context->Returns.Head;
    uint64_t earliest;

    if (slot == NET_SLOT_NONE) {
        return OS_ENOENT;
    }
    earliest = context->Storage[slot].RetryAt;
    for (; slot != NET_SLOT_NONE; slot = context->ReturnLinks[slot].Next) {
        if (context->Storage[slot].RetryAt < earliest) {
            earliest = context->Storage[slot].RetryAt;
        }
    }
    *deadlineOut = earliest;
    return OS_EOK;
}

oserr_t
NetStorageCompleteReturn(
    _In_ NetPacketContext_t*       context,
    _In_ const NetStorageReturn_t* ret)
{
    NetStorage_t* storage;
    oserr_t       oserr;

    oserr = __ResolveReturn(context, ret, &storage);
    if (oserr != OS_EOK) {
        return oserr;
    }

    context->Stats.ExternalInUse--;
    context->Stats.ExternalReturnPending--;
    context->Stats.ExternalReturns++;

    storage->Data = NULL;
    storage->Capacity = 0;
    storage->InitEnd = 0;
    storage->ReturnKey = 0;
    // A record that is retired here was still returned, so the result is the
    // same.
    __ReleaseRecord(&context->FreeExternals, storage, ret->Storage);
    return OS_EOK;
}

oserr_t
NetStorageRetryReturn(
    _In_ NetPacketContext_t*       context,
    _In_ const NetStorageReturn_t* ret,
    _In_ uint64_t                  retryAt)
{
    NetStorage_t* storage;
    oserr_t       oserr;

    oserr = __ResolveReturn(context, ret, &storage);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (storage->Attempts == UINT32_MAX) {
        return OS_EOVERFLOW;
    }

    storage->Attempts++;
    storage->RetryAt = retryAt;
    __QueueReturn(context, storage, ret->Storage);
    context->Stats.ExternalReturnRetries++;
    return OS_EOK;
}

oserr_t
NetStorageFailReturn(
    _In_ NetPacketContext_t*       context,
    _In_ const NetStorageReturn_t* ret)
{
    NetStorage_t* storage;
    oserr_t       oserr;

    oserr = __ResolveReturn(context, ret, &storage);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The record stays charged. It is the only trace of a buffer the adapter
    // may still consider ours, so it is kept for diagnostics.
    storage->State = NET_STORAGE_RETURN_FAILED;
    context->Stats.ExternalReturnPending--;
    context->Stats.ExternalReturnFailed++;
    ERROR("NET-STORAGE: external storage %u (key 0x%llx) could not be returned and is faulted",
          ret->Storage, (unsigned long long)storage->ReturnKey);
    return OS_EOK;
}
