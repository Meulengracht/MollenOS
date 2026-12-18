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
 * ICMP for IPv4 (RFC 792). This stage answers echo requests ("ping"), sends
 * destination unreachable for the transports, and ignores every other message
 * it receives. An echo request to a broadcast address is not answered, which
 * RFC 1122 section 3.2.2.6 allows. Otherwise one request could make every
 * host on the link answer at once.
 *
 * An echo reply carries the same bytes as its request. The request is copied
 * into storage of the stack before the reply is made, so the receive buffer of
 * the adapter goes back at once, also when the reply has to wait for the link
 * address of the sender.
 *
 * Destination unreachable (type 3) tells the sender of a datagram that it could
 * not be delivered, for example because no socket has its port. The message
 * quotes the IPv4 header of the datagram with its options and the first eight
 * bytes of its payload, which hold the ports of UDP and TCP. The quote is
 * copied too. RFC 1122 section 3.2.2 lists when such an error must not be
 * sent, and NetIcmpSendUnreachable checks those rules. A token bucket in the
 * configuration limits how many errors leave per second, so a flood of
 * datagrams to closed ports does not turn into a flood of errors.
 *
 * The replies and the errors are sent as data packets, not as control packets.
 * A flood can therefore not use up the reserve that ARP needs. All of them are
 * charged to one account of the output engine, which limits how many can wait
 * at the same time. A message that would pass that limit is not sent.
 *
 * The module is a protocol module of the stack (see core/module.h). It
 * receives through the IPv4 module and takes part in the shutdown, since the
 * output engine reports the end of every message to it. Only the stack worker
 * may call these functions.
 */

#ifndef __NETD_IPV4_ICMP_H__
#define __NETD_IPV4_ICMP_H__

#include "ipv4.h"

// Codes of destination unreachable (RFC 792 and RFC 1122 section 3.2.2.1).
#define NET_ICMP_UNREACHABLE_NETWORK  0
#define NET_ICMP_UNREACHABLE_HOST     1
#define NET_ICMP_UNREACHABLE_PROTOCOL 2
#define NET_ICMP_UNREACHABLE_PORT     3
// The highest code that RFC 1122 and RFC 1812 define for destination
// unreachable.
#define NET_ICMP_UNREACHABLE_MAX_CODE 15

/**
 * @brief Why an error was not sent. Each suppressed error is counted for
 * exactly one reason, in the order of this list.
 */
enum NetIcmpSuppress {
    // The datagram is itself an ICMP error message, or an ICMP message too
    // short to tell.
    NET_ICMP_SUPPRESS_ICMP_ERROR = 0,
    // The datagram was sent to a broadcast or multicast address.
    NET_ICMP_SUPPRESS_DESTINATION,
    // The datagram is a fragment, but not the first one.
    NET_ICMP_SUPPRESS_FRAGMENT,
    // The source of the datagram is not the address of one host: 0.0.0.0,
    // broadcast, multicast or loopback.
    NET_ICMP_SUPPRESS_SOURCE,
    // The rate limit of the configuration was reached.
    NET_ICMP_SUPPRESS_RATE,
    NET_ICMP_SUPPRESS_COUNT
};

/**
 * @brief Settings of the module.
 */
typedef struct NetIcmpConfig {
    // The time to live of the replies and errors. Must be nonzero.
    uint8_t  HopLimit;
    // The account of the output engine that the replies and errors are
    // charged to (see NetOutputRequest_t).
    uint64_t Account;
    // The rate limit of the errors, a token bucket. One token is added every
    // 1/ErrorsPerSecond seconds, up to ErrorBurst tokens, and each error takes
    // one. The bucket starts full. ErrorsPerSecond must be from 1 to
    // 1000000000, and ErrorBurst must be nonzero. Echo replies are not
    // limited by it.
    uint32_t ErrorsPerSecond;
    uint32_t ErrorBurst;
} NetIcmpConfig_t;

/**
 * @brief Counters. Received counts every ICMP message that was handed over.
 * RepliesAccepted counts the replies the output engine took. Each of those
 * ends in RepliesSent or RepliesFailed. ErrorsAccepted counts the errors the
 * output engine took, and each ends in ErrorsSent or ErrorsFailed.
 */
typedef struct NetIcmpStats {
    uint64_t Received;
    // Shorter than an ICMP header, or with a wrong checksum.
    uint64_t Malformed;
    // A valid message of a type that is not handled.
    uint64_t Unhandled;
    uint64_t EchoRequests;
    // Echo requests to a broadcast address. They get no reply.
    uint64_t EchoToBroadcast;
    uint64_t RepliesAccepted;
    // The reply could not be made or the output engine refused it.
    uint64_t RepliesRefused;
    uint64_t RepliesSent;
    uint64_t RepliesFailed;
    // Errors that the rules or the rate limit kept back, by reason.
    uint64_t ErrorsSuppressed[NET_ICMP_SUPPRESS_COUNT];
    uint64_t ErrorsAccepted;
    // The error could not be made or the output engine refused it.
    uint64_t ErrorsRefused;
    uint64_t ErrorsSent;
    uint64_t ErrorsFailed;
} NetIcmpStats_t;

typedef struct NetIcmp NetIcmp_t;

/**
 * @brief Creates the module, adds it to the stack and registers it for ICMP
 * with the IPv4 module.
 *
 * @param services What the stack offers (see NetCoreGetServices).
 * @param ipv4     The IPv4 module that hands over the ICMP messages.
 * @param icmpOut  Receives the module, for NetIcmpSendUnreachable and
 *                 statistics. The stack frees it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, a zero hop limit or
 *         a rate limit outside its range, OS_EOOM, the error of AddModule, or
 *         OS_EEXISTS if ICMP already has a handler. After an error the stack
 *         must be destroyed, because it may already hold the module.
 */
__EXTERN oserr_t
NetIcmpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetIpv4_t*                 ipv4,
    _In_  const NetIcmpConfig_t*     config,
    _Out_ NetIcmp_t**                icmpOut);

/**
 * @brief Sends destination unreachable to the sender of a received datagram.
 * A transport calls it while it still holds the datagram, for example UDP
 * when no socket has the destination port. The error goes back through the
 * interface the datagram arrived on. Its source is the address the datagram
 * was sent to when that address is assigned to the interface, as it is for
 * every datagram that IPv4 delivers.
 *
 * No error is sent, and the reason is counted in ErrorsSuppressed, when one of
 * these holds, checked in this order (RFC 1122 section 3.2.2):
 *   - The datagram is an ICMP error message (type 3, 4, 5, 11 or 12), or an
 *     ICMP message without a type byte.
 *   - Its destination is a broadcast or multicast address.
 *   - It is a fragment other than the first.
 *   - Its source is 0.0.0.0, a broadcast, multicast or loopback address.
 *   - The rate limit is reached.
 * The packet metadata does not say if the frame was sent to the link
 * broadcast address, so that case is not checked.
 *
 * @param now    Time at which the datagram is handled, in monotonic
 *               nanoseconds.
 * @param packet The received frame, as IPv4 handed it to the transport. It is
 *               only read and stays with the caller. Its network layer range
 *               must be set, which IPv4 does before it hands a packet on.
 * @param header The checked IPv4 header of the datagram.
 * @param code   The code of the error, NET_ICMP_UNREACHABLE_PORT for example.
 *               At most NET_ICMP_UNREACHABLE_MAX_CODE.
 * @return OS_EOK if the output engine took the error, OS_ECANCELLED if a rule
 *         or the rate limit kept it back, OS_EINVALPARAMS for a missing
 *         argument, a code that is too large or a packet without its network
 *         layer range, or the error of the packet layer or of
 *         NetOutputSubmit. Every result but OS_EINVALPARAMS is counted, so a
 *         transport need not count it again.
 */
__EXTERN oserr_t
NetIcmpSendUnreachable(
    _In_ NetIcmp_t*             icmp,
    _In_ uint64_t               now,
    _In_ const NetPacketRef_t*  packet,
    _In_ const NetIpv4Header_t* header,
    _In_ uint8_t                code);

/**
 * @brief Copies out the counters of the module.
 */
__EXTERN void
NetIcmpGetStats(
    _In_  NetIcmp_t*      icmp,
    _Out_ NetIcmpStats_t* statsOut);

#endif //!__NETD_IPV4_ICMP_H__
