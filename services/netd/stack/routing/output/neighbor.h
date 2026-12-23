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
 * The neighbor cache: the link addresses of the other hosts on a link.
 *
 * A neighbor is another host on the same link. Before an IP packet can be sent
 * to it, its link address (MAC) must be known. A resolution protocol, such as
 * ARP for IPv4, asks for it and learns it from the answer. The cache remembers
 * the answers for a while, so that only the first packet has to wait.
 *
 * The cache does the parts that do not depend on the protocol:
 *   - It gives the IP output engine the link address of a next hop. If the
 *     address is not known yet, it has the protocol send a request and reports
 *     OS_EINPROGRESS. The packet then waits in the cache, as a finished frame on
 *     the entry of its next hop.
 *   - It sends a request again when no answer came, and gives up after a number
 *     of tries.
 *   - It checks an address that was learned some time ago when a packet uses it
 *     again, and forgets an address that no packet uses.
 *   - It drops the entries of an interface, or all entries, when told to.
 *
 * The protocol decides what is learned. It reads and checks its own messages,
 * and hands the cache the addresses it learned from them.
 *
 * Every entry is keyed by the interface and the address, and is in one of
 * five states:
 *   INCOMPLETE   A request was sent to every host on the link and no answer
 *                has arrived.
 *   REACHABLE    The link address was learned a short time ago.
 *   STALE        The link address was learned longer ago and may be out of
 *                date. No packet has used it since then.
 *   PROBING      A packet used a STALE entry. A request was sent to the known
 *                link address alone, to check that the neighbor still has it.
 *   UNREACHABLE  Nobody answered. The entry is kept for a short time, so that
 *                packets to the address fail at once and no new request is
 *                sent for each of them.
 *
 * Packets are sent to the known link address in REACHABLE, STALE and PROBING,
 * so an address that is in use never makes a packet wait again while its
 * neighbor answers. Everything the protocol learns about a neighbor makes its
 * entry REACHABLE. A PROBING entry whose neighbor does not answer is removed,
 * and the next packet starts over with a request to every host.
 *
 * A frame only waits on an INCOMPLETE entry, and at most
 * NET_NEIGHBOR_MAX_WAITING wait on each. When there are that many, the oldest
 * one makes room for the new one. Every frame that the cache takes leaves it
 * exactly once:
 *   - The answer arrives. The frames are sent in the same call, oldest first
 *     (NetOutputSendWaiting).
 *   - The last request got no answer, or the entry is dropped with its
 *     interface. The frames end with OS_EHOSTUNREACHABLE.
 *   - The whole cache is flushed at shutdown. The frames end with OS_ECANCELLED.
 *   - The next request gets no timer. The frames end with OS_EBUSY.
 *   - A newer frame takes the place of the oldest one. The oldest goes back to
 *     the caller of NetNeighborCacheQueueFrame, which ends it.
 * The cache takes all frames off an entry before it sends or ends the first.
 *
 * The cache has a fixed number of entries. When it is full, one entry makes
 * room for a new one. The first of these that exists is taken:
 *   1. The STALE entry that no packet has used for the longest time.
 *   2. The UNREACHABLE entry that would be removed first.
 *   3. The REACHABLE entry that would become STALE first.
 *   4. The PROBING entry whose next retry comes first.
 * An INCOMPLETE entry is never taken, because a packet waits for it. This also
 * keeps the frames that wait on it.
 *
 * Every entry has one timer while it exists. The timer events carry the number
 * of the protocol module that holds the cache, since the stack hands an event
 * to the module whose number it carries. That module passes them on with
 * NetNeighborCacheOnTimer.
 *
 * Nothing here takes a lock. Only the stack worker may call these functions.
 */

#ifndef __NETD_OUTPUT_NEIGHBOR_H__
#define __NETD_OUTPUT_NEIGHBOR_H__

#include "output.h"
#include "../../base/util/timer.h"

// The most frames that wait for the link address of one neighbor. A datagram
// socket may have this many datagrams under way, so a client that sends that
// many to a new host loses none of them.
#define NET_NEIGHBOR_MAX_WAITING 4

/**
 * @brief Limits of a cache. All but StaleNanoseconds must be nonzero.
 */
typedef struct NetNeighborConfig {
    // The number of entries.
    uint32_t MaxNeighbors;
    // How many requests are sent for one address before the cache gives up. A
    // check of a known address sends as many.
    uint32_t MaxRequests;
    // The time between two requests for one address.
    uint64_t RetryNanoseconds;
    // A known address is used without a check for this time after it was
    // learned. Then its entry becomes STALE.
    uint64_t ReachableNanoseconds;
    // A STALE entry that no packet uses is removed after this time. With zero
    // it is removed at once, so an address is forgotten when its reachable
    // time ends.
    uint64_t StaleNanoseconds;
    // An address that did not answer is asked for again after this time at
    // the earliest.
    uint64_t UnreachableNanoseconds;
} NetNeighborConfig_t;

/**
 * @brief Sends one request for the link address of an address on an interface.
 * The protocol looks up the interface, its adapter and the source address
 * every time, since they may have changed since the last request.
 *
 * @param now             Time of the request, in monotonic nanoseconds.
 * @param linkDestination Link address the request is sent to, NET_MAC_SIZE
 *        bytes. This is the broadcast address while the link address of the
 *        neighbor is not known, and the known link address for a check.
 * @return OS_EOK if the request was handed to the adapter. OS_ENOENT or
 *         OS_ENOTCONNECTED if no request can be sent from this interface
 *         until something changes there: the interface is gone, has no
 *         adapter or has no address to ask from. Any other error is taken as
 *         temporary, for example OS_EBUSY for an adapter without room.
 */
typedef oserr_t (*NetNeighborSendRequest_t)(
    _In_ void*                    context,
    _In_ uint64_t                 now,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ const NetAddress_t*      address,
    _In_ const uint8_t*           linkDestination);

/**
 * @brief What the protocol gives a new cache.
 */
typedef struct NetNeighborCacheSetup {
    NetNeighborConfig_t      Config;
    // The timer queue of the stack. Must outlive the cache.
    NetTimerQueue_t*         Timers;
    // The output engine that sends and ends the waiting frames. Must outlive the
    // cache. With NULL no frame can wait.
    NetOutput_t*             Output;
    // Sends the requests of the protocol, with Context as its context.
    NetNeighborSendRequest_t SendRequest;
    void*                    Context;
} NetNeighborCacheSetup_t;

/**
 * @brief Counters of a cache. Resolved counts the addresses that were learned
 * for an entry that existed without a link address, and Unanswered the
 * addresses that nobody answered for, also when the address was known and only
 * checked. Refused counts the neighbors that could not be remembered, because
 * the cache was full of entries that cannot make room or no timer was free.
 * Evicted counts the entries that made room for another.
 */
typedef struct NetNeighborStats {
    uint64_t Resolved;
    uint64_t Unanswered;
    uint64_t Refused;
    uint64_t Evicted;
} NetNeighborStats_t;

typedef struct NetNeighborCache NetNeighborCache_t;

/**
 * @brief Allocates an empty cache.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a zero limit, or
 *         OS_EOOM.
 */
__EXTERN oserr_t
NetNeighborCacheCreate(
    _In_  const NetNeighborCacheSetup_t* setup,
    _Out_ NetNeighborCache_t**           cacheOut);

/**
 * @brief Frees a cache. Timers that are still scheduled are not cancelled and
 * waiting frames are not ended, so the cache must be flushed first while the
 * timer queue still exists. NULL is allowed.
 */
__EXTERN void
NetNeighborCacheDestroy(
    _In_ NetNeighborCache_t* cache);

/**
 * @brief Sets the module number that the timer events of the cache carry. A
 * module gets its number when the stack adds it, and it must have its cache
 * before that, since the stack frees the module with everything it holds.
 * Must be called before the first resolve or learn.
 */
__EXTERN void
NetNeighborCacheSetModule(
    _In_ NetNeighborCache_t* cache,
    _In_ uint32_t            module);

/**
 * @brief Gives the link address of an address on an interface. A miss adds an
 * INCOMPLETE entry and sends the first request. The first call that finds a
 * STALE entry gets its link address at once and starts the check of it.
 *
 * @param address Address to resolve. Addresses are compared as whole values,
 *        so the protocol must hand over the same value for the same address.
 * @return OS_EOK with the neighbor if the address is known. OS_EINPROGRESS if
 *         a request is on its way, in which case a frame may wait for the
 *         answer (NetNeighborCacheQueueFrame). OS_EHOSTUNREACHABLE if nobody
 *         answered, or no request can be sent from the interface. OS_EBUSY if
 *         the cache is full and no entry can make room, or no timer is free.
 */
__EXTERN oserr_t
NetNeighborCacheResolve(
    _In_  NetNeighborCache_t*      cache,
    _In_  uint64_t                 now,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _In_  const NetAddress_t*      address,
    _Out_ NetNeighbor_t*           neighborOut);

/**
 * @brief Lets a finished frame wait for the link address of a neighbor. The
 * caller has just got OS_EINPROGRESS from NetNeighborCacheResolve for the same
 * interface and address. The top of this file lists how the wait ends.
 *
 * @param frame      Frame to keep. On success its packet belongs to the cache.
 * @param droppedOut Receives the oldest frame of the entry if it had to make
 *                   room. The caller must end it (NetOutputEndWaiting). Its
 *                   packet reference is invalid if no frame was dropped.
 * @return OS_EOK, OS_ENOENT if the address has no entry or its entry is not
 *         INCOMPLETE, or OS_ENOTSUPPORTED for a cache without an output engine.
 *         On failure the frame stays with the caller and nothing changed.
 */
__EXTERN oserr_t
NetNeighborCacheQueueFrame(
    _In_  NetNeighborCache_t*            cache,
    _In_  const NetInterfaceRef_t*       interfaceRef,
    _In_  const NetAddress_t*            address,
    _In_  const NetOutputWaitingFrame_t* frame,
    _Out_ NetOutputWaitingFrame_t*       droppedOut);

/**
 * @brief Records the link address of a neighbor that the protocol learned. An
 * entry that exists is always brought up to date and becomes REACHABLE. The
 * frames that wait for the address are sent before this returns.
 *
 * @param linkAddress Link address of the neighbor, NET_MAC_SIZE bytes.
 * @param mayAdd      Whether a new entry is made when none exists. The
 *                    protocol decides this. A neighbor that could not be
 *                    remembered is counted in Refused.
 */
__EXTERN void
NetNeighborCacheLearn(
    _In_ NetNeighborCache_t*      cache,
    _In_ uint64_t                 now,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ const NetAddress_t*      address,
    _In_ const uint8_t*           linkAddress,
    _In_ bool                     mayAdd);

/**
 * @brief Handles an expired timer of the cache: sends a request again, gives
 * up on an address, makes an entry STALE or removes it. An event whose entry is
 * gone is ignored.
 *
 * @param event An event that the stack handed to the module of the cache.
 */
__EXTERN void
NetNeighborCacheOnTimer(
    _In_ NetNeighborCache_t*    cache,
    _In_ uint64_t               now,
    _In_ const NetTimerEvent_t* event);

/**
 * @brief Drops every entry of one interface and cancels their timers. Frames
 * that wait for one of the entries end with OS_EHOSTUNREACHABLE.
 */
__EXTERN void
NetNeighborCacheFlushInterface(
    _In_ NetNeighborCache_t*      cache,
    _In_ const NetInterfaceRef_t* interfaceRef);

/**
 * @brief Drops every entry and cancels every timer of the cache, for the
 * shutdown of its module. Waiting frames end with OS_ECANCELLED.
 */
__EXTERN void
NetNeighborCacheFlushAll(
    _In_ NetNeighborCache_t* cache);

/**
 * @return The number of entries in the cache. Each has one timer.
 */
__EXTERN uint32_t
NetNeighborCacheGetCount(
    _In_ NetNeighborCache_t* cache);

/**
 * @brief Copies out the counters of the cache.
 */
__EXTERN void
NetNeighborCacheGetStats(
    _In_  NetNeighborCache_t* cache,
    _Out_ NetNeighborStats_t* statsOut);

#endif //!__NETD_OUTPUT_NEIGHBOR_H__
