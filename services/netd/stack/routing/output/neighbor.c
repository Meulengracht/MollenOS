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
 *
 * The frames that wait for a link address are kept in one array with room for
 * NET_NEIGHBOR_MAX_WAITING frames per entry. A record of that array is either in
 * the list of an INCOMPLETE entry or in the list of free records.
 */

#include "neighbor.h"
#include "../../base/util/indexlist.h"
#include "../../base/util/slot.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

enum __NeighborState {
    // The record holds no entry.
    NEIGHBOR_NONE = 0,
    NEIGHBOR_INCOMPLETE,
    NEIGHBOR_REACHABLE,
    NEIGHBOR_STALE,
    NEIGHBOR_PROBING,
    NEIGHBOR_UNREACHABLE
};

// The states whose entries can make room for a new one, in the order they are
// tried. An INCOMPLETE entry is not among them, because a packet waits for it.
static const enum __NeighborState g_evictionOrder[] = {
    NEIGHBOR_STALE,
    NEIGHBOR_UNREACHABLE,
    NEIGHBOR_REACHABLE,
    NEIGHBOR_PROBING
};

static const uint8_t g_broadcastLink[NET_MAC_SIZE] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

/**
 * One cache entry.
 */
typedef struct __Neighbor {
    enum __NeighborState State;
    NetInterfaceRef_t    Interface;
    NetAddress_t         Address;
    uint8_t              LinkAddress[NET_MAC_SIZE];
    // The value reported to the output engine. It changes when a link address
    // is learned and when the cache gives up on the address. An entry that
    // becomes STALE or PROBING keeps it, since its link address stays in use.
    uint64_t             Generation;
    // The requests sent for an INCOMPLETE or PROBING entry.
    uint32_t             RequestsSent;
    // The last time a packet used the link address, or the time the entry was
    // made if none has.
    uint64_t             LastUsed;
    // The time at which Timer fires.
    uint64_t             Deadline;
    NetTimerRef_t        Timer;
    // The frames that wait for the link address, oldest first, and how many
    // there are. Only an INCOMPLETE entry has any.
    NetIndexList_t       Waiting;
    uint32_t             WaitingCount;
} __Neighbor_t;

struct NetNeighborCache {
    NetNeighborCacheSetup_t  Setup;
    // The number of the module that receives the timer events.
    uint32_t                 Module;
    // Which slots hold an entry, and one record per slot. The array of
    // records belongs to Slots.
    NetSlotTable_t           Slots;
    __Neighbor_t*            Neighbors;
    // The records of the frames that wait, NET_NEIGHBOR_MAX_WAITING for each
    // slot, and their links. An entry can use any free record.
    NetOutputWaitingFrame_t* Frames;
    NetIndexLink_t*          FrameLinks;
    NetIndexList_t           FreeFrames;
    // The Generation that the next changed entry gets.
    uint64_t                 NextGeneration;
    NetNeighborStats_t       Stats;
};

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

/**
 * The frames that wait for a link address. A list is always taken off its entry
 * before the first frame of it is sent or ended, so nothing that runs on the
 * way can find a frame a second time.
 */

// Takes the whole list of waiting frames off an entry. The entry has none
// afterwards.
static NetIndexList_t
__TakeWaiting(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot)
{
    __Neighbor_t*  neighbor = &cache->Neighbors[slot];
    NetIndexList_t waiting = neighbor->Waiting;

    NetIndexListInit(&neighbor->Waiting);
    neighbor->WaitingCount = 0;
    return waiting;
}

// Takes the oldest frame out of a list and frees its record. Returns false if
// the list is empty.
static bool
__PopFrame(
    _In_  NetNeighborCache_t*      cache,
    _In_  NetIndexList_t*          list,
    _Out_ NetOutputWaitingFrame_t* frameOut)
{
    uint32_t index = list->Head;

    if (index == NET_SLOT_NONE) {
        return false;
    }
    *frameOut = cache->Frames[index];
    NetIndexListRemove(list, cache->FrameLinks, index);
    NetIndexListAppend(&cache->FreeFrames, cache->FrameLinks, index);
    return true;
}

// Sends every frame of a list that was taken off its entry, oldest first.
static void
__SendFrames(
    _In_ NetNeighborCache_t* cache,
    _In_ NetIndexList_t*     list,
    _In_ const uint8_t*      linkAddress)
{
    NetOutputWaitingFrame_t frame;

    while (__PopFrame(cache, list, &frame)) {
        NetOutputSendWaiting(cache->Setup.Output, &frame, linkAddress);
    }
}

// Ends every frame of a list that was taken off its entry, without sending it.
static void
__EndFrames(
    _In_ NetNeighborCache_t* cache,
    _In_ NetIndexList_t*     list,
    _In_ oserr_t             status)
{
    NetOutputWaitingFrame_t frame;

    while (__PopFrame(cache, list, &frame)) {
        NetOutputEndWaiting(cache->Setup.Output, &frame, status);
    }
}

// Removes an entry and gives its slot back. No frame may wait for the entry,
// see __RemoveAndEnd.
static void
__Remove(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot)
{
    __StopTimer(cache, slot);
    memset(&cache->Neighbors[slot], 0, sizeof(__Neighbor_t));
    NetSlotTableRelease(&cache->Slots, slot);
}

// Removes an entry and ends the frames that wait for it with status.
static void
__RemoveAndEnd(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot,
    _In_ oserr_t             status)
{
    NetIndexList_t waiting = __TakeWaiting(cache, slot);

    __Remove(cache, slot);
    __EndFrames(cache, &waiting, status);
}

// Returns the time that orders the entries of one state for eviction. The entry
// with the lowest time goes first.
static uint64_t
__EvictionTime(
    _In_ const __Neighbor_t* neighbor)
{
    if (neighbor->State == NEIGHBOR_STALE) {
        return neighbor->LastUsed;
    }
    return neighbor->Deadline;
}

// Returns the slot of the entry in the given state that makes room first, or
// NET_SLOT_NONE if no entry is in that state.
static uint32_t
__FindVictim(
    _In_ const NetNeighborCache_t* cache,
    _In_ enum __NeighborState      state)
{
    uint32_t victim = NET_SLOT_NONE;
    uint32_t i;

    for (i = 0; i < cache->Slots.Capacity; i++) {
        const __Neighbor_t* neighbor = &cache->Neighbors[i];
        if (!NetSlotTableIsUsed(&cache->Slots, i) || neighbor->State != state) {
            continue;
        }
        if (victim == NET_SLOT_NONE ||
            __EvictionTime(neighbor) < __EvictionTime(&cache->Neighbors[victim])) {
            victim = i;
        }
    }
    return victim;
}

// Removes one entry to make room, from the first state of g_evictionOrder that
// has one. Returns false if every entry is INCOMPLETE.
static bool
__EvictOne(
    _In_ NetNeighborCache_t* cache)
{
    uint32_t victim;
    uint32_t i;

    for (i = 0; i < sizeof(g_evictionOrder) / sizeof(g_evictionOrder[0]); i++) {
        victim = __FindVictim(cache, g_evictionOrder[i]);
        if (victim != NET_SLOT_NONE) {
            __Remove(cache, victim);
            cache->Stats.Evicted++;
            return true;
        }
    }
    return false;
}

// Takes a slot for a new entry and fills in what every state has in common.
// The caller sets the state and starts the timer.
static oserr_t
__Add(
    _In_  NetNeighborCache_t*      cache,
    _In_  uint64_t                 now,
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
    neighbor->LastUsed = now;
    NetIndexListInit(&neighbor->Waiting);
    *slotOut = slot;
    return OS_EOK;
}

// Records the link address of a neighbor and starts the time for which it is
// used without a check. An entry that cannot get a timer is removed, since it
// would never be forgotten.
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

// Has the protocol send a request for the address of an entry. A PROBING entry
// asks its neighbor alone, and an INCOMPLETE entry asks every host on the link.
static oserr_t
__SendRequest(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot,
    _In_ uint64_t            now)
{
    const __Neighbor_t* neighbor = &cache->Neighbors[slot];
    const uint8_t*      linkDestination = g_broadcastLink;

    if (neighbor->State == NEIGHBOR_PROBING) {
        linkDestination = neighbor->LinkAddress;
    }
    return cache->Setup.SendRequest(
        cache->Setup.Context,
        now,
        &neighbor->Interface,
        &neighbor->Address,
        linkDestination
    );
}

/**
 * Looking up link addresses for the output engine.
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

    oserr = __Add(cache, now, interfaceRef, address, &slot);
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

// Starts the check of a STALE entry. The caller has copied the link address
// out, since an entry that cannot get a timer is removed.
static void
__StartProbing(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot,
    _In_ uint64_t            now)
{
    __Neighbor_t* neighbor = &cache->Neighbors[slot];
    oserr_t       oserr;

    neighbor->State = NEIGHBOR_PROBING;
    // A request that cannot be sent still counts as a try, and the timer sends
    // the next one.
    (void)__SendRequest(cache, slot, now);
    neighbor->RequestsSent = 1;

    oserr = __StartTimer(cache, slot, now, cache->Setup.Config.RetryNanoseconds);
    if (oserr != OS_EOK) {
        // Without a timer the check would never end.
        cache->Stats.Refused++;
        __Remove(cache, slot);
    }
}

oserr_t
NetNeighborCacheResolve(
    _In_  NetNeighborCache_t*      cache,
    _In_  uint64_t                 now,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _In_  const NetAddress_t*      address,
    _Out_ NetNeighbor_t*           neighborOut)
{
    __Neighbor_t* neighbor;
    uint32_t      slot;

    slot = __Find(cache, interfaceRef, address);
    if (slot == NET_SLOT_NONE) {
        return __StartResolving(cache, now, interfaceRef, address);
    }

    neighbor = &cache->Neighbors[slot];
    switch (neighbor->State) {
        case NEIGHBOR_REACHABLE:
        case NEIGHBOR_STALE:
        case NEIGHBOR_PROBING:
            memcpy(neighborOut->LinkAddress, neighbor->LinkAddress, NET_MAC_SIZE);
            neighborOut->Generation = neighbor->Generation;
            neighbor->LastUsed = now;
            if (neighbor->State == NEIGHBOR_STALE) {
                __StartProbing(cache, slot, now);
            }
            return OS_EOK;
        case NEIGHBOR_INCOMPLETE:
            return OS_EINPROGRESS;
        default:
            return OS_EHOSTUNREACHABLE;
    }
}

oserr_t
NetNeighborCacheQueueFrame(
    _In_  NetNeighborCache_t*            cache,
    _In_  const NetInterfaceRef_t*       interfaceRef,
    _In_  const NetAddress_t*            address,
    _In_  const NetOutputWaitingFrame_t* frame,
    _Out_ NetOutputWaitingFrame_t*       droppedOut)
{
    __Neighbor_t* neighbor;
    uint32_t      slot;
    uint32_t      index;

    memset(droppedOut, 0, sizeof(*droppedOut));
    if (cache->Setup.Output == NULL) {
        ERROR("NET-NEIGHBOR: a cache without an output engine cannot hold a frame");
        return OS_ENOTSUPPORTED;
    }

    slot = __Find(cache, interfaceRef, address);
    if (slot == NET_SLOT_NONE) {
        ERROR("NET-NEIGHBOR: refusing a frame for an address without an entry on interface slot %u",
              interfaceRef->Slot);
        return OS_ENOENT;
    }
    neighbor = &cache->Neighbors[slot];
    if (neighbor->State != NEIGHBOR_INCOMPLETE) {
        // No answer is expected for such an entry, so nothing would end the wait.
        ERROR("NET-NEIGHBOR: refusing a frame for neighbor slot %u in state %u", slot, (uint32_t)neighbor->State);
        return OS_ENOENT;
    }

    // A full list makes room with its oldest frame, which is not empty here.
    if (neighbor->WaitingCount == NET_NEIGHBOR_MAX_WAITING) {
        (void)__PopFrame(cache, &neighbor->Waiting, droppedOut);
        neighbor->WaitingCount--;
    }

    // There are records for a full list on every slot, and this list is not
    // full, so a free record always exists.
    index = cache->FreeFrames.Head;
    NetIndexListRemove(&cache->FreeFrames, cache->FrameLinks, index);
    cache->Frames[index] = *frame;
    NetIndexListAppend(&neighbor->Waiting, cache->FrameLinks, index);
    neighbor->WaitingCount++;
    return OS_EOK;
}

/**
 * Learning.
 */

// Tells if packets are sent to the link address of an entry in this state. No
// frame waits for such an entry.
static bool
__HasLinkAddress(
    _In_ enum __NeighborState state)
{
    return state == NEIGHBOR_REACHABLE || state == NEIGHBOR_STALE || state == NEIGHBOR_PROBING;
}

void
NetNeighborCacheLearn(
    _In_ NetNeighborCache_t*      cache,
    _In_ uint64_t                 now,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ const NetAddress_t*      address,
    _In_ const uint8_t*           linkAddress,
    _In_ bool                     mayAdd)
{
    __Neighbor_t*  neighbor;
    NetIndexList_t waiting;
    uint32_t       slot;
    bool           hadLinkAddress;
    oserr_t        oserr;

    slot = __Find(cache, interfaceRef, address);
    if (slot == NET_SLOT_NONE) {
        if (!mayAdd) {
            return;
        }
        if (__Add(cache, now, interfaceRef, address, &slot) != OS_EOK) {
            // The refusal is counted by __Add.
            return;
        }
        // A failure removes the entry and is counted there.
        (void)__SetReachable(cache, slot, now, linkAddress);
        return;
    }

    neighbor = &cache->Neighbors[slot];
    hadLinkAddress = __HasLinkAddress(neighbor->State);
    waiting = __TakeWaiting(cache, slot);
    oserr = __SetReachable(cache, slot, now, linkAddress);
    if (oserr == OS_EOK && !hadLinkAddress) {
        cache->Stats.Resolved++;
    }

    // A failure removed the entry and is counted there. The answer itself is
    // good, so the frames that waited for it leave all the same.
    __SendFrames(cache, &waiting, linkAddress);
}

/**
 * Timers.
 */

// The reachable time of an entry is over. The link address stays in use, and
// the next packet that uses it starts a check.
static void
__SetStale(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot,
    _In_ uint64_t            now)
{
    oserr_t oserr;

    cache->Neighbors[slot].State = NEIGHBOR_STALE;
    oserr = __StartTimer(cache, slot, now, cache->Setup.Config.StaleNanoseconds);
    if (oserr != OS_EOK) {
        // Without a timer the entry would never be forgotten.
        cache->Stats.Refused++;
        __Remove(cache, slot);
    }
}

// The retry time of an INCOMPLETE or PROBING entry is over. Either the next
// request goes out, or the cache gives up on the address.
static void
__OnRetry(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            slot,
    _In_ uint64_t            now)
{
    __Neighbor_t*  neighbor = &cache->Neighbors[slot];
    NetIndexList_t waiting;
    uint64_t       delay = cache->Setup.Config.RetryNanoseconds;
    oserr_t        waitingStatus = OS_EBUSY;
    oserr_t        oserr;

    if (neighbor->RequestsSent >= cache->Setup.Config.MaxRequests) {
        cache->Stats.Unanswered++;
        if (neighbor->State == NEIGHBOR_PROBING) {
            // The address may have moved to another link address, so the next
            // packet asks every host on the link. No frame waits for the
            // entry.
            __Remove(cache, slot);
            return;
        }
        neighbor->State = NEIGHBOR_UNREACHABLE;
        neighbor->Generation = cache->NextGeneration++;
        delay = cache->Setup.Config.UnreachableNanoseconds;
        waitingStatus = OS_EHOSTUNREACHABLE;
    } else {
        // A request that cannot be sent still counts as a try, so that the
        // entry does not wait forever on an interface that never sends.
        (void)__SendRequest(cache, slot, now);
        neighbor->RequestsSent++;
    }

    oserr = __StartTimer(cache, slot, now, delay);
    if (oserr != OS_EOK) {
        // If requests were left to send, the host may still be there. The
        // frames then end with OS_EBUSY, as for a cache without room.
        cache->Stats.Refused++;
        __RemoveAndEnd(cache, slot, waitingStatus);
        return;
    }
    if (neighbor->State == NEIGHBOR_UNREACHABLE) {
        waiting = __TakeWaiting(cache, slot);
        __EndFrames(cache, &waiting, waitingStatus);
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

    switch (neighbor->State) {
        case NEIGHBOR_INCOMPLETE:
        case NEIGHBOR_PROBING:
            __OnRetry(cache, slot, now);
            break;
        case NEIGHBOR_REACHABLE:
            __SetStale(cache, slot, now);
            break;
        default:
            // A STALE address that no packet used is forgotten, and an
            // UNREACHABLE address may be asked for again.
            __Remove(cache, slot);
            break;
    }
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
            __RemoveAndEnd(cache, i, OS_EHOSTUNREACHABLE);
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
            __RemoveAndEnd(cache, i, OS_ECANCELLED);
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

    // StaleNanoseconds may be zero, see NetNeighborConfig_t.
    return setup->Timers != NULL && setup->SendRequest != NULL &&
           config->MaxNeighbors != 0 && config->MaxRequests != 0 &&
           config->RetryNanoseconds != 0 && config->ReachableNanoseconds != 0 &&
           config->UnreachableNanoseconds != 0;
}

// Allocates the records of the waiting frames and puts all of them on the free
// list. The caller destroys the cache after a failure.
static oserr_t
__CreateFrames(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            maxNeighbors)
{
    uint32_t i;

    cache->Frames = calloc(maxNeighbors, NET_NEIGHBOR_MAX_WAITING * sizeof(NetOutputWaitingFrame_t));
    cache->FrameLinks = calloc(maxNeighbors, NET_NEIGHBOR_MAX_WAITING * sizeof(NetIndexLink_t));
    if (cache->Frames == NULL || cache->FrameLinks == NULL) {
        ERROR("NET-NEIGHBOR: failed to allocate the waiting frames of %u neighbors", maxNeighbors);
        return OS_EOOM;
    }

    NetIndexListInit(&cache->FreeFrames);
    for (i = 0; i < maxNeighbors * NET_NEIGHBOR_MAX_WAITING; i++) {
        NetIndexListAppend(&cache->FreeFrames, cache->FrameLinks, i);
    }
    return OS_EOK;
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
    oserr = __CreateFrames(cache, setup->Config.MaxNeighbors);
    if (oserr != OS_EOK) {
        NetNeighborCacheDestroy(cache);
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
    free(cache->FrameLinks);
    free(cache->Frames);
    free(cache);
}

void
NetNeighborCacheSetModule(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            module)
{
    cache->Module = module;
}
