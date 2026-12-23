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
 * Private types and helpers shared by the pure DHCP client core files:
 *
 *   client.c   state machine, retransmission timers and reply handling
 *   lease.c    validating OFFER and ACK fields and computing lease timestamps
 *   message.c  wire format: writing DISCOVER/REQUEST and reading reply bytes
 *
 * Code outside the client core uses client.h and never this header.
 */

#ifndef __NETD_DHCP_CLIENT_PRIVATE_H__
#define __NETD_DHCP_CLIENT_PRIVATE_H__

#include "client.h"

// The number of nanoseconds in one second.
#define NET_DHCP_NANOSECONDS_PER_SECOND 1000000000ULL

// The fixed fields of a message end at offset 236. The magic cookie follows,
// and the options start at offset 240 (RFC 2131 section 3).
#define NET_DHCP_OPTIONS_OFFSET 240

// Option 51 with this value is a lease that never ends (RFC 2132 section 9.2).
#define NET_DHCP_INFINITE_LEASE 0xFFFFFFFFU

/**
 * @brief The message types of option 53 (RFC 2132 section 9.6). The client
 * sends DISCOVER and REQUEST, and takes OFFER, ACK and NAK.
 */
enum NetDhcpMessageType {
    NET_DHCP_MESSAGE_NONE = 0,
    NET_DHCP_MESSAGE_DISCOVER,
    NET_DHCP_MESSAGE_OFFER,
    NET_DHCP_MESSAGE_REQUEST,
    NET_DHCP_MESSAGE_DECLINE,
    NET_DHCP_MESSAGE_ACK,
    NET_DHCP_MESSAGE_NAK,
    NET_DHCP_MESSAGE_RELEASE,
    NET_DHCP_MESSAGE_INFORM
};

// The highest message type that RFC 2132 defines.
#define NET_DHCP_MESSAGE_MAX NET_DHCP_MESSAGE_INFORM

/**
 * @brief Controls whether outgoing messages set the BOOTP BROADCAST flag
 * (RFC 2131 section 4.1). An unconfigured interface cannot receive unicast
 * replies and requests broadcast replies.
 */
enum NetDhcpReplyMode {
    NET_DHCP_REPLY_UNICAST = 0,
    NET_DHCP_REPLY_BROADCAST
};

/**
 * @brief The values of one message the client sends. An address whose family
 * is NET_FAMILY_NONE is left out: ClientAddress is then sent as 0.0.0.0, and
 * RequestedAddress (option 50) and Server (option 54) are not sent.
 */
typedef struct NetDhcpOutgoing {
    enum NetDhcpMessageType Type;
    uint32_t                TransactionId;
    // The seconds since the client began the exchange (secs).
    uint16_t                Seconds;
    enum NetDhcpReplyMode   ReplyMode;
    // ciaddr, the address the client has, in RENEWING and REBINDING.
    NetAddress_t            ClientAddress;
    NetAddress_t            RequestedAddress;
    NetAddress_t            Server;
    // chaddr, the link address of the interface.
    uint8_t                 LinkAddress[NET_MAC_SIZE];
} NetDhcpOutgoing_t;

/**
 * @brief The values of one received reply that the client uses. An address
 * that the reply did not carry has the family NET_FAMILY_NONE, and a time
 * that it did not carry is zero. Zero is never a valid lease time, T1 or T2
 * from a server. A router, DNS, T1 or T2 option of a wrong size counts as not
 * carried, since a lease can do without them.
 */
typedef struct NetDhcpReply {
    enum NetDhcpMessageType Type;
    uint32_t                TransactionId;
    // yiaddr, the address the server offers or gives.
    NetAddress_t            YourAddress;
    uint8_t                 LinkAddress[NET_MAC_SIZE];
    // Option 54, 1, 3 (the first router) and 6 (the first servers).
    NetAddress_t            Server;
    NetAddress_t            SubnetMask;
    NetAddress_t            Router;
    NetAddress_t            DnsServers[NET_DHCP_MAX_DNS_SERVERS];
    uint32_t                DnsServerCount;
    // Options 51, 58 and 59, in seconds.
    uint32_t                LeaseSeconds;
    uint32_t                RenewSeconds;
    uint32_t                RebindSeconds;
} NetDhcpReply_t;

/**
 * @brief Makes a lease from an OFFER or an ACK (lease.c). The address, the
 * server, the lease time and the subnet mask must be usable. A router that no
 * host can have is left out of the lease (see NetDhcpLease_t.IgnoredRouter),
 * and T1 and T2 that do not fit the lease are replaced by their defaults.
 *
 * @param reply    The reply of the server.
 * @param start    When the REQUEST was sent, in monotonic nanoseconds. The
 *                 times of the lease count from here. For an OFFER, which is
 *                 only checked, any time will do.
 * @param leaseOut Receives the lease on success.
 * @return OS_EOK, or OS_EPROTOCOL for an unusable reply (see
 *         NET_DHCP_DROP_UNUSABLE).
 */
oserr_t
NetDhcpMakeLease(
    _In_  const NetDhcpReply_t* reply,
    _In_  uint64_t              start,
    _Out_ NetDhcpLease_t*       leaseOut);

/**
 * @brief Writes one message into buffer (message.c): the fixed fields, the
 * magic cookie, options 53, 50, 54 and 55 and the end option, filled with
 * zeros up to NET_DHCP_MESSAGE_SIZE bytes.
 *
 * @param capacity  The bytes buffer can hold.
 * @param lengthOut Receives the length of the message.
 * @return OS_EOK, or OS_EBUFFER if capacity is below NET_DHCP_MESSAGE_SIZE.
 */
oserr_t
NetDhcpWriteMessage(
    _In_  const NetDhcpOutgoing_t* message,
    _Out_ uint8_t*                 buffer,
    _In_  uint32_t                 capacity,
    _Out_ uint32_t*                lengthOut);

/**
 * @brief Reads a received reply from a byte slice (message.c).
 *
 * @param data     The UDP payload bytes.
 * @param length   Length of data in bytes.
 * @param replyOut Receives the parsed reply on success.
 * @return OS_EOK, or OS_EPROTOCOL for a message that is not a valid DHCP reply
 *         (see NET_DHCP_DROP_MALFORMED).
 */
oserr_t
NetDhcpReadReply(
    _In_  const uint8_t*  data,
    _In_  uint32_t        length,
    _Out_ NetDhcpReply_t* replyOut);

#endif //!__NETD_DHCP_CLIENT_PRIVATE_H__
