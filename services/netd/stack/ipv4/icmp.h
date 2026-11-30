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
 * ICMP for IPv4 (RFC 792). This stage answers echo requests ("ping") and
 * ignores every other message.
 *
 * An echo reply carries the same bytes as its request. The request is copied
 * into storage of the stack before the reply is made, so the receive buffer of
 * the adapter goes back at once, also when the reply has to wait for the link
 * address of the sender.
 *
 * The replies are sent as data packets, not as control packets. A flood of
 * echo requests can therefore not use up the reserve that ARP needs. All
 * replies are charged to one account of the output engine, which limits how
 * many of them can wait at the same time. A request that comes in while that
 * limit is reached gets no reply.
 *
 * The module is a protocol module of the stack (see core/module.h). It
 * receives through the IPv4 module and takes part in the shutdown, since the
 * output engine reports the end of every reply to it. Only the stack worker
 * may call these functions.
 */

#ifndef __NETD_IPV4_ICMP_H__
#define __NETD_IPV4_ICMP_H__

#include "ipv4.h"

/**
 * @brief Settings of the module.
 */
typedef struct NetIcmpConfig {
    // The time to live of the replies. Must be nonzero.
    uint8_t  HopLimit;
    // The account of the output engine that the replies are charged to (see
    // NetOutputRequest_t).
    uint64_t Account;
} NetIcmpConfig_t;

/**
 * @brief Counters. Received counts every ICMP message that was handed over.
 * RepliesAccepted counts the replies the output engine took. Each of those
 * ends in RepliesSent or RepliesFailed.
 */
typedef struct NetIcmpStats {
    uint64_t Received;
    // Shorter than an ICMP header, or with a wrong checksum.
    uint64_t Malformed;
    // A valid message of a type that is not handled.
    uint64_t Unhandled;
    uint64_t EchoRequests;
    uint64_t RepliesAccepted;
    // The reply could not be made or the output engine refused it.
    uint64_t RepliesRefused;
    uint64_t RepliesSent;
    uint64_t RepliesFailed;
} NetIcmpStats_t;

typedef struct NetIcmp NetIcmp_t;

/**
 * @brief Creates the module, adds it to the stack and registers it for ICMP
 * with the IPv4 module.
 *
 * @param services What the stack offers (see NetCoreGetServices).
 * @param ipv4     The IPv4 module that hands over the ICMP messages.
 * @param icmpOut  Receives the module, for statistics. The stack frees it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a zero hop limit,
 *         OS_EOOM, the error of AddModule, or OS_EEXISTS if ICMP already has a
 *         handler. After an error the stack must be destroyed, because it may
 *         already hold the module.
 */
__EXTERN oserr_t
NetIcmpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetIpv4_t*                 ipv4,
    _In_  const NetIcmpConfig_t*     config,
    _Out_ NetIcmp_t**                icmpOut);

/**
 * @brief Copies out the counters of the module.
 */
__EXTERN void
NetIcmpGetStats(
    _In_  NetIcmp_t*      icmp,
    _Out_ NetIcmpStats_t* statsOut);

#endif //!__NETD_IPV4_ICMP_H__
