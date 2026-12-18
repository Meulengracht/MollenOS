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
 * ARP for IPv4 over Ethernet (RFC 826).
 *
 * Before an IPv4 packet can be sent to another host on the same link, the link
 * address (MAC) of that host must be known. ARP asks for it with a broadcast
 * request and learns it from the reply.
 *
 * This module does three things:
 *   - It answers requests for the addresses that are assigned to the interface
 *     a request arrived on.
 *   - It decides which senders of received messages are remembered, and hands
 *     them to its neighbor cache (output/neighbor.h).
 *   - It is the IPv4 neighbor resolver of the IP output engine. The cache
 *     answers, and asks this module to send a request when an address is not
 *     known yet. The limited broadcast address 255.255.255.255 needs no
 *     request: it always maps to the Ethernet broadcast address.
 *
 * The cache keeps the learned addresses, sends a request again when no reply
 * came, gives up after a number of tries and forgets an address after some
 * time. The entries of an interface are dropped when its adapter is detached
 * or the interface is removed.
 *
 * The module is a protocol module of the stack (see core/module.h). NetArpAdd
 * creates it and adds it. The stack then calls it for ARP frames, timers and
 * interface events, and frees it when the stack is destroyed.
 */

#ifndef __NETD_IPV4_ARP_H__
#define __NETD_IPV4_ARP_H__

#include "../../core/module.h"
#include "../../routing/output/neighbor.h"

/**
 * @brief Limits of the module. They are the limits of its neighbor cache, see
 * NetNeighborConfig_t.
 */
typedef NetNeighborConfig_t NetArpConfig_t;

/**
 * @brief Counters. Every received frame is counted once in Received, and then
 * either in one of the Dropped counters or as a request or a reply. Resolved,
 * Unanswered, CacheRefused, Evicted and Neighbors are those of the neighbor
 * cache (see NetNeighborStats_t).
 */
typedef struct NetArpStats {
    uint64_t Received;
    uint64_t RequestsReceived;
    uint64_t RepliesReceived;
    // The module was quiesced for shutdown and takes no more frames.
    uint64_t DroppedQuiesced;
    // Too short, or not ARP for IPv4 over Ethernet.
    uint64_t DroppedMalformed;
    // The interface is not usable, or the frame came from an adapter that is
    // no longer attached to it.
    uint64_t DroppedInterface;
    // The frame was sent by this host and came back.
    uint64_t DroppedOwn;
    // Another host used an address that is assigned to this host.
    uint64_t Conflicts;
    uint64_t RequestsSent;
    uint64_t RepliesSent;
    uint64_t TransmitFailures;
    // Next hops of 255.255.255.255 that were given the Ethernet broadcast
    // address without asking the cache.
    uint64_t Broadcasts;
    // Addresses that were learned, and addresses that nobody answered for.
    uint64_t Resolved;
    uint64_t Unanswered;
    // A neighbor that could not be remembered, because the cache was full of
    // entries that cannot make room or no timer was free.
    uint64_t CacheRefused;
    uint64_t Evicted;
    // Entries in the cache now.
    uint32_t Neighbors;
} NetArpStats_t;

typedef struct NetArp NetArp_t;

/**
 * @brief Creates the module, adds it to the stack and makes it the neighbor
 * resolver of IPv4 in the output engine.
 *
 * @param services What the stack offers (see NetCoreGetServices).
 * @param arpOut   Receives the module, for statistics. The stack frees it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a zero limit,
 *         OS_EOOM, the error of AddModule (for example OS_EEXISTS if ARP
 *         frames already have a handler), or OS_EEXISTS if IPv4 already has a
 *         resolver. After an error the stack must be destroyed, because it may
 *         already hold the module.
 */
__EXTERN oserr_t
NetArpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  const NetArpConfig_t*      config,
    _Out_ NetArp_t**                 arpOut);

/**
 * @brief Copies out the counters of the module, with those of its neighbor
 * cache.
 */
__EXTERN void
NetArpGetStats(
    _In_  NetArp_t*      arp,
    _Out_ NetArpStats_t* statsOut);

#endif //!__NETD_IPV4_ARP_H__
