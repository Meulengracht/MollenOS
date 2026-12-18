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
 * The neighbor cache. See neighbor.h for what it does and for the states of an
 * entry.
 *
 * The cache is a slot table (util/slot.h) with one neighbor record per slot.
 * Every entry has exactly one timer while it exists. The timer event carries
 * the slot and its generation, so an event that is still in the timer queue
 * when its entry is removed names no entry any more.
 */

#include "neighbor.h"
#include "../../base/util/slot.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

enum __NeighborState {
    // The record holds no entry.
    NEIGHBOR_NONE = 0,
    NEIGHBOR_INCOMPLETE,
    NEIGHBOR_REACHABLE,
    NEIGHBOR_UNREACHABLE
};

/**
 * One cache entry.
 */
typedef struct __Neighbor {
    enum __NeighborState State;
    NetInterfaceRef_t    Interface;
    NetAddress_t         Address;
    uint8_t              LinkAddress[NET_MAC_SIZE];
    // The value reported to the output engine. It changes whenever the entry
    // changes.
    uint64_t             Generation;
    // The requests sent for an INCOMPLETE entry.
    uint32_t             RequestsSent;
    // The time at which Timer fires.
    uint64_t             Deadline;
    NetTimerRef_t        Timer;
} __Neighbor_t;

struct NetNeighborCache {
    NetNeighborCacheSetup_t Setup;
    // The number of the module that receives the timer events.
    uint32_t                Module;
    // Which slots hold an entry, and one record per slot. The array of
    // records belongs to Slots.
    NetSlotTable_t          Slots;
    __Neighbor_t*           Neighbors;
    // The Generation that the next changed entry gets.
    uint64_t                NextGeneration;
    NetNeighborStats_t      Stats;
};

// Tells the output engine that requests which wait for a neighbor of this
// interface should try again.
static void
__NotifyChanged(
    _In_ NetNeighborCache_t*      cache,
    _In_ const NetInterfaceRef_t* interfaceRef)
{
    if (cache->Setup.Output != NULL) {
        NetOutputNeighborChanged(cache->Setup.Output, interfaceRef);
    }
}

// Returns the slot of the entry for an address on an interface, or
// NET_SLOT_NONE.
static uint32_t
__Find(
    _In_ const NetNeighborCache_t* cache,
    _In_ const NetInterfaceRef_t*  interfaceRef,
    _In_ const NetAddress_t*       address)
{
    uint32_t i;

    for (i = 0; i < cache->Slots.Capacity; i++) {
        const __Neighbor_t* neighbor = &cache->Neighbors[i];
        if (NetSlotTableIsUsed(&cache->Slots, i) &&
            NetInterfaceRefEquals(&neighbor->Interface, interfaceRef) &&
            NetAddressEquals(&neighbor->Address, address)) {
            return i;
        }
    }
    return NET_SLOT_NONE;
}

// Cancels the timer of an entry, if it has one.
static void
__StopTimer(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot)
{
    __Neighbor_t* neighbor = &cache->Neighbors[slot];
    oserr_t       oserr;

    if (neighbor->Timer.Generation == 0) {
        return;
    }
    oserr = NetTimerCancel(cache->Setup.Timers, &neighbor->Timer);
    if (oserr != OS_EOK) {
        // The timer is cleared when it fires, so it should still be pending.
        ERROR("NET-NEIGHBOR: cancelling the timer of neighbor slot %u failed: %u", slot, oserr);
    }
    memset(&neighbor->Timer, 0, sizeof(NetTimerRef_t));
}

// Makes the timer of an entry fire delay nanoseconds after now. A timer that
// the entry already has is replaced.
static oserr_t
__StartTimer(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot,
    _In_ uint64_t            now,
    _In_ uint64_t            delay)
{
    __Neighbor_t*   neighbor = &cache->Neighbors[slot];
    NetTimerEvent_t event;
    oserr_t         oserr;

    __StopTimer(cache, slot);

    event.Module = cache->Module;
    event.Kind = 0;
    event.TargetId = slot;
    event.TargetGeneration = cache->Slots.Status[slot].Generation;
    neighbor->Deadline = now + delay;
    oserr = NetTimerSchedule(cache->Setup.Timers, neighbor->Deadline, &event, &neighbor->Timer);
    if (oserr != OS_EOK) {
        WARNING("NET-NEIGHBOR: no timer for neighbor slot %u: %u", slot, oserr);
        memset(&neighbor->Timer, 0, sizeof(NetTimerRef_t));
        return oserr;
    }
    return OS_EOK;
}

// Removes an entry and gives its slot back.
static void
__Remove(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot)
{
    __StopTimer(cache, slot);
    memset(&cache->Neighbors[slot], 0, sizeof(__Neighbor_t));
    NetSlotTableRelease(&cache->Slots, slot);
}

// Removes the REACHABLE entry that would be forgotten first, to make room.
// Entries that wait for a reply are never removed, because a packet waits for
// each of them.
static bool
__EvictOne(
    _In_ NetNeighborCache_t* cache)
{
    uint32_t victim = NET_SLOT_NONE;
    uint32_t i;

    for (i = 0; i < cache->Slots.Capacity; i++) {
        const __Neighbor_t* neighbor = &cache->Neighbors[i];
        if (!NetSlotTableIsUsed(&cache->Slots, i) || neighbor->State != NEIGHBOR_REACHABLE) {
            continue;
        }
        if (victim == NET_SLOT_NONE || neighbor->Deadline < cache->Neighbors[victim].Deadline) {
            victim = i;
        }
    }
    if (victim == NET_SLOT_NONE) {
        return false;
    }
    __Remove(cache, victim);
    cache->Stats.Evicted++;
    return true;
}

// Takes a slot for a new entry and fills in what every state has in common.
// The caller sets the state and starts the timer.
static oserr_t
__Add(
    _In_  NetNeighborCache_t*      cache,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _In_  const NetAddress_t*      address,
    _Out_ uint32_t*                slotOut)
{
    __Neighbor_t* neighbor;
    uint64_t      generation;
    uint32_t      slot;
    oserr_t       oserr;

    if (!NetSlotTableHasFree(&cache->Slots) && !__EvictOne(cache)) {
        cache->Stats.Refused++;
        return OS_EBUSY;
    }

    oserr = NetSlotTableTake(&cache->Slots, &slot, &generation);
    if (oserr != OS_EOK) {
        // A slot that was just evicted can be retired instead of freed.
        cache->Stats.Refused++;
        return oserr;
    }

    neighbor = &cache->Neighbors[slot];
    memset(neighbor, 0, sizeof(__Neighbor_t));
    neighbor->Interface = *interfaceRef;
    neighbor->Address = *address;
    *slotOut = slot;
    return OS_EOK;
}

// Records the link address of a neighbor and starts the time after which it
// is forgotten. An entry that cannot get a timer is removed, since it would
// never be forgotten.
static oserr_t
__SetReachable(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot,
    _In_ uint64_t            now,
    _In_ const uint8_t*      linkAddress)
{
    __Neighbor_t* neighbor = &cache->Neighbors[slot];
    oserr_t       oserr;

    neighbor->State = NEIGHBOR_REACHABLE;
    memcpy(neighbor->LinkAddress, linkAddress, NET_MAC_SIZE);
    neighbor->Generation = cache->NextGeneration++;
    neighbor->RequestsSent = 0;

    oserr = __StartTimer(cache, slot, now, cache->Setup.Config.ReachableNanoseconds);
    if (oserr != OS_EOK) {
        cache->Stats.Refused++;
        __Remove(cache, slot);
        return oserr;
    }
    return OS_EOK;
}

// Has the protocol send a request for the address of an entry.
static oserr_t
__SendRequest(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot,
    _In_ uint64_t            now)
{
    const __Neighbor_t* neighbor = &cache->Neighbors[slot];

    return cache->Setup.SendRequest(cache->Setup.Context, now, &neighbor->Interface, &neighbor->Address);
}

/**
 * Resolving for the output engine.
 */

// Starts asking for an address that is not in the cache.
static oserr_t
__StartResolving(
    _In_ NetNeighborCache_t*      cache,
    _In_ uint64_t                 now,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ const NetAddress_t*      address)
{
    __Neighbor_t* neighbor;
    uint32_t      slot;
    oserr_t       oserr;

    oserr = __Add(cache, interfaceRef, address, &slot);
    if (oserr != OS_EOK) {
        return oserr;
    }
    neighbor = &cache->Neighbors[slot];
    neighbor->State = NEIGHBOR_INCOMPLETE;
    neighbor->Generation = cache->NextGeneration++;

    oserr = __SendRequest(cache, slot, now);
    if (oserr == OS_ENOENT || oserr == OS_ENOTCONNECTED) {
        // The interface is gone, has no adapter or has no address to ask
        // from. Trying again later would not change that.
        __Remove(cache, slot);
        return OS_EHOSTUNREACHABLE;
    }
    // Any other failure is temporary, for example an adapter without room.
    // The request still counts as a try, and the timer sends the next one.
    neighbor->RequestsSent = 1;

    oserr = __StartTimer(cache, slot, now, cache->Setup.Config.RetryNanoseconds);
    if (oserr != OS_EOK) {
        // Without a timer the entry would wait for a reply forever.
        cache->Stats.Refused++;
        __Remove(cache, slot);
        return OS_EBUSY;
    }
    return OS_EINPROGRESS;
}

oserr_t
NetNeighborCacheResolve(
    _In_  NetNeighborCache_t*      cache,
    _In_  uint64_t                 now,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _In_  const NetAddress_t*      address,
    _Out_ NetNeighbor_t*           neighborOut)
{
    const __Neighbor_t* neighbor;
    uint32_t            slot;

    slot = __Find(cache, interfaceRef, address);
    if (slot == NET_SLOT_NONE) {
        return __StartResolving(cache, now, interfaceRef, address);
    }

    neighbor = &cache->Neighbors[slot];
    switch (neighbor->State) {
        case NEIGHBOR_REACHABLE:
            memcpy(neighborOut->LinkAddress, neighbor->LinkAddress, NET_MAC_SIZE);
            neighborOut->Generation = neighbor->Generation;
            return OS_EOK;
        case NEIGHBOR_INCOMPLETE:
            return OS_EINPROGRESS;
        default:
            return OS_EHOSTUNREACHABLE;
    }
}

/**
 * Learning.
 */

void
NetNeighborCacheLearn(
    _In_ NetNeighborCache_t*      cache,
    _In_ uint64_t                 now,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ const NetAddress_t*      address,
    _In_ const uint8_t*           linkAddress,
    _In_ bool                     mayAdd)
{
    __Neighbor_t* neighbor;
    uint32_t      slot;
    bool          wasReachable;
    bool          sameLink;

    slot = __Find(cache, interfaceRef, address);
    if (slot == NET_SLOT_NONE) {
        if (!mayAdd) {
            return;
        }
        if (__Add(cache, interfaceRef, address, &slot) != OS_EOK) {
            // The refusal is counted by __Add.
            return;
        }
        // A failure removes the entry and is counted there.
        (void)__SetReachable(cache, slot, now, linkAddress);
        return;
    }

    neighbor = &cache->Neighbors[slot];
    wasReachable = neighbor->State == NEIGHBOR_REACHABLE;
    sameLink = memcmp(neighbor->LinkAddress, linkAddress, NET_MAC_SIZE) == 0;
    if (__SetReachable(cache, slot, now, linkAddress) != OS_EOK) {
        // The entry is gone. Senders that waited for it must find that out.
        __NotifyChanged(cache, interfaceRef);
        return;
    }
    if (!wasReachable) {
        cache->Stats.Resolved++;
    }
    if (!wasReachable || !sameLink) {
        __NotifyChanged(cache, interfaceRef);
    }
}

/**
 * Timers.
 */

// The retry time of an entry that waits for a reply is over. Either the next
// request goes out, or the cache gives up on the address.
static void
__OnRetry(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot,
    _In_ uint64_t            now)
{
    __Neighbor_t*     neighbor = &cache->Neighbors[slot];
    NetInterfaceRef_t interfaceRef = neighbor->Interface;
    uint64_t          delay = cache->Setup.Config.RetryNanoseconds;
    oserr_t           oserr;

    if (neighbor->RequestsSent >= cache->Setup.Config.MaxRequests) {
        neighbor->State = NEIGHBOR_UNREACHABLE;
        neighbor->Generation = cache->NextGeneration++;
        delay = cache->Setup.Config.UnreachableNanoseconds;
        cache->Stats.Unanswered++;
    } else {
        // A request that cannot be sent still counts as a try, so that the
        // entry does not wait forever on an interface that never sends.
        (void)__SendRequest(cache, slot, now);
        neighbor->RequestsSent++;
    }

    oserr = __StartTimer(cache, slot, now, delay);
    if (oserr != OS_EOK) {
        cache->Stats.Refused++;
        __Remove(cache, slot);
        __NotifyChanged(cache, &interfaceRef);
        return;
    }
    if (neighbor->State == NEIGHBOR_UNREACHABLE) {
        // Senders that wait for this neighbor try again and are refused.
        __NotifyChanged(cache, &interfaceRef);
    }
}

void
NetNeighborCacheOnTimer(
    _In_ NetNeighborCache_t*    cache,
    _In_ uint64_t               now,
    _In_ const NetTimerEvent_t* event)
{
    __Neighbor_t* neighbor;
    uint32_t      slot;

    if (event->TargetId >= cache->Slots.Capacity) {
        return;
    }
    slot = (uint32_t)event->TargetId;
    if (!NetSlotTableIsCurrent(&cache->Slots, slot, event->TargetGeneration)) {
        // The entry was removed while its timer waited.
        return;
    }

    // The timer queue removed the timer before it handed out the event.
    neighbor = &cache->Neighbors[slot];
    memset(&neighbor->Timer, 0, sizeof(NetTimerRef_t));

    if (neighbor->State == NEIGHBOR_INCOMPLETE) {
        __OnRetry(cache, slot, now);
        return;
    }
    // A known address is forgotten, and an address that did not answer may be
    // asked for again.
    __Remove(cache, slot);
}

/**
 * Flushing and the lifetime of the cache.
 */

void
NetNeighborCacheFlushInterface(
    _In_ NetNeighborCache_t*      cache,
    _In_ const NetInterfaceRef_t* interfaceRef)
{
    uint32_t i;

    for (i = 0; i < cache->Slots.Capacity; i++) {
        if (NetSlotTableIsUsed(&cache->Slots, i) &&
            NetInterfaceRefEquals(&cache->Neighbors[i].Interface, interfaceRef)) {
            __Remove(cache, i);
        }
    }
}

void
NetNeighborCacheFlushAll(
    _In_ NetNeighborCache_t* cache)
{
    uint32_t i;

    for (i = 0; i < cache->Slots.Capacity; i++) {
        if (NetSlotTableIsUsed(&cache->Slots, i)) {
            __Remove(cache, i);
        }
    }
}

uint32_t
NetNeighborCacheGetCount(
    _In_ NetNeighborCache_t* cache)
{
    return cache->Slots.UsedCount;
}

void
NetNeighborCacheGetStats(
    _In_  NetNeighborCache_t* cache,
    _Out_ NetNeighborStats_t* statsOut)
{
    *statsOut = cache->Stats;
}

static bool
__SetupIsValid(
    _In_ const NetNeighborCacheSetup_t* setup)
{
    const NetNeighborConfig_t* config = &setup->Config;

    return setup->Timers != NULL && setup->SendRequest != NULL &&
           config->MaxNeighbors != 0 && config->MaxRequests != 0 &&
           config->RetryNanoseconds != 0 && config->ReachableNanoseconds != 0 &&
           config->UnreachableNanoseconds != 0;
}

oserr_t
NetNeighborCacheCreate(
    _In_  const NetNeighborCacheSetup_t* setup,
    _Out_ NetNeighborCache_t**           cacheOut)
{
    NetNeighborCache_t* cache;
    oserr_t             oserr;

    if (setup == NULL || cacheOut == NULL || !__SetupIsValid(setup)) {
        return OS_EINVALPARAMS;
    }

    cache = calloc(1, sizeof(NetNeighborCache_t));
    if (cache == NULL) {
        ERROR("NET-NEIGHBOR: failed to allocate the neighbor cache");
        return OS_EOOM;
    }

    // The slot table logs why it could not be set up.
    oserr = NetSlotTableInit(&cache->Slots, "neighbor", setup->Config.MaxNeighbors, sizeof(__Neighbor_t));
    if (oserr != OS_EOK) {
        free(cache);
        return oserr;
    }
    cache->Neighbors = cache->Slots.Records;
    cache->Setup = *setup;
    // A zeroed neighbor value carries generation zero, so entries start at one.
    cache->NextGeneration = 1;
    *cacheOut = cache;
    return OS_EOK;
}

void
NetNeighborCacheDestroy(
    _In_ NetNeighborCache_t* cache)
{
    if (cache == NULL) {
        return;
    }
    NetSlotTableDestroy(&cache->Slots);
    free(cache);
}

void
NetNeighborCacheSetModule(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            module)
{
    cache->Module = module;
}
