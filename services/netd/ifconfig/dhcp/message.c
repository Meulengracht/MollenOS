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
 * The wire format of the DHCP client: writing the messages it sends, and
 * reading the replies it gets. See client-private.h.
 *
 * A message is a BOOTP message (RFC 951) with the DHCP options after the
 * magic cookie (RFC 2131 section 3, RFC 2132). The fields are big-endian.
 */

#include "client-private.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <string.h>

// Where the fixed fields are, in bytes from the start of the message.
#define __OFFSET_OP      0
#define __OFFSET_HTYPE   1
#define __OFFSET_HLEN    2
#define __OFFSET_XID     4
#define __OFFSET_SECS    8
#define __OFFSET_FLAGS   10
#define __OFFSET_CIADDR  12
#define __OFFSET_YIADDR  16
#define __OFFSET_CHADDR  28
#define __OFFSET_COOKIE  236
#define __COOKIE_SIZE    4

// The values of op, and of htype and hlen for Ethernet.
#define __OP_REQUEST     1
#define __OP_REPLY       2
#define __HTYPE_ETHERNET 1

// The BROADCAST bit of the flags field.
#define __FLAG_BROADCAST 0x8000

// The options the client sends or reads (RFC 2132).
#define __OPTION_PAD            0
#define __OPTION_SUBNET_MASK    1
#define __OPTION_ROUTER         3
#define __OPTION_DNS_SERVER     6
#define __OPTION_REQUESTED      50
#define __OPTION_LEASE_TIME     51
#define __OPTION_MESSAGE_TYPE   53
#define __OPTION_SERVER         54
#define __OPTION_PARAMETERS     55
#define __OPTION_RENEWAL_TIME   58
#define __OPTION_REBINDING_TIME 59
#define __OPTION_END            255

// The magic cookie, 99.130.83.99 (RFC 2131 section 3).
static const uint8_t g_cookie[__COOKIE_SIZE] = { 99, 130, 83, 99 };

// The options the client asks the server for (option 55).
static const uint8_t g_parameters[] = {
    __OPTION_SUBNET_MASK, __OPTION_ROUTER, __OPTION_DNS_SERVER, __OPTION_LEASE_TIME,
    __OPTION_SERVER, __OPTION_RENEWAL_TIME, __OPTION_REBINDING_TIME
};

/**
 * Writing.
 */

// Appends one option at *position. The caller made sure that the message has
// room for it, so the position never passes NET_DHCP_MESSAGE_SIZE.
static void
__PutOption(
    _InOut_ uint8_t*       buffer,
    _InOut_ uint32_t*      position,
    _In_    uint8_t        code,
    _In_    const uint8_t* value,
    _In_    uint8_t        size)
{
    buffer[(*position)++] = code;
    buffer[(*position)++] = size;
    memcpy(&buffer[*position], value, size);
    *position += size;
}

oserr_t
NetDhcpWriteMessage(
    _In_  const NetDhcpOutgoing_t* message,
    _Out_ uint8_t*                 buffer,
    _In_  uint32_t                 capacity,
    _Out_ uint32_t*                lengthOut)
{
    uint32_t position = NET_DHCP_OPTIONS_OFFSET;
    uint8_t  type = (uint8_t)message->Type;

    // The largest message has the type, the requested address, the server,
    // the parameter list and the end option after the cookie, which is 33
    // bytes, so NET_DHCP_MESSAGE_SIZE always holds it.
    _Static_assert(NET_DHCP_OPTIONS_OFFSET + 3 + 6 + 6 + 2 + sizeof(g_parameters) + 1 <= NET_DHCP_MESSAGE_SIZE,
                   "a DHCP message does not fit NET_DHCP_MESSAGE_SIZE");
    if (capacity < NET_DHCP_MESSAGE_SIZE) {
        return OS_EBUFFER;
    }

    memset(buffer, 0, NET_DHCP_MESSAGE_SIZE);
    buffer[__OFFSET_OP] = __OP_REQUEST;
    buffer[__OFFSET_HTYPE] = __HTYPE_ETHERNET;
    buffer[__OFFSET_HLEN] = NET_MAC_SIZE;
    DDKWriteBe32(&buffer[__OFFSET_XID], message->TransactionId);
    DDKWriteBe16(&buffer[__OFFSET_SECS], message->Seconds);
    if (message->ReplyMode == NET_DHCP_REPLY_BROADCAST) {
        DDKWriteBe16(&buffer[__OFFSET_FLAGS], __FLAG_BROADCAST);
    }
    if (message->ClientAddress.Family == NET_FAMILY_IPV4) {
        memcpy(&buffer[__OFFSET_CIADDR], message->ClientAddress.Bytes, NET_IPV4_SIZE);
    }
    memcpy(&buffer[__OFFSET_CHADDR], message->LinkAddress, NET_MAC_SIZE);
    memcpy(&buffer[__OFFSET_COOKIE], g_cookie, __COOKIE_SIZE);

    __PutOption(buffer, &position, __OPTION_MESSAGE_TYPE, &type, 1);
    if (message->RequestedAddress.Family == NET_FAMILY_IPV4) {
        __PutOption(buffer, &position, __OPTION_REQUESTED, message->RequestedAddress.Bytes, NET_IPV4_SIZE);
    }
    if (message->Server.Family == NET_FAMILY_IPV4) {
        __PutOption(buffer, &position, __OPTION_SERVER, message->Server.Bytes, NET_IPV4_SIZE);
    }
    __PutOption(buffer, &position, __OPTION_PARAMETERS, g_parameters, sizeof(g_parameters));
    buffer[position] = __OPTION_END;

    *lengthOut = NET_DHCP_MESSAGE_SIZE;
    return OS_EOK;
}

/**
 * Reading.
 */

// Takes the addresses of an option whose value is a list of IPv4 addresses,
// at most capacity of them. Returns OS_EOK, or OS_EPROTOCOL for an empty list
// or a size that is not a multiple of four.
static oserr_t
__TakeAddresses(
    _In_  const uint8_t* value,
    _In_  uint32_t       size,
    _Out_ NetAddress_t*  addressesOut,
    _In_  uint32_t       capacity,
    _Out_ uint32_t*      countOut)
{
    uint32_t count = size / NET_IPV4_SIZE;
    uint32_t i;

    if (size == 0 || (size % NET_IPV4_SIZE) != 0) {
        return OS_EPROTOCOL;
    }
    if (count > capacity) {
        count = capacity;
    }
    for (i = 0; i < count; i++) {
        NetAddressFromIpv4(&value[i * NET_IPV4_SIZE], &addressesOut[i]);
    }
    *countOut = count;
    return OS_EOK;
}

// Stores one of the options that a lease can do without: the router, the DNS
// servers, T1 or T2. An option of a wrong size is ignored, as if the server had
// not sent it.
static void
__TakeOptionalOption(
    _InOut_ NetDhcpReply_t* reply,
    _In_    uint8_t         code,
    _In_    const uint8_t*  value,
    _In_    uint32_t        size)
{
    uint32_t count;
    oserr_t  oserr = OS_EOK;

    if (code == __OPTION_ROUTER) {
        // The first router is the one the default route goes through.
        oserr = __TakeAddresses(value, size, &reply->Router, 1, &count);
    } else if (code == __OPTION_DNS_SERVER) {
        oserr = __TakeAddresses(value, size, reply->DnsServers, NET_DHCP_MAX_DNS_SERVERS, &reply->DnsServerCount);
    } else if (size != sizeof(uint32_t)) {
        oserr = OS_EPROTOCOL;
    } else if (code == __OPTION_RENEWAL_TIME) {
        reply->RenewSeconds = DDKReadBe32(value);
    } else {
        reply->RebindSeconds = DDKReadBe32(value);
    }
    if (oserr != OS_EOK) {
        TRACE("NET-DHCP: ignored option %u with a size of %u bytes: %u", code, size, oserr);
    }
}

// Stores one parsed DHCP option in reply, ignoring unsupported options.
// Returns OS_EOK, or OS_EPROTOCOL for an unknown message type or an invalid
// size of an option that a lease needs.
static oserr_t
__TakeOption(
    _InOut_ NetDhcpReply_t* reply,
    _In_    uint8_t         code,
    _In_    const uint8_t*  value,
    _In_    uint32_t        size)
{
    switch (code) {
        case __OPTION_MESSAGE_TYPE:
            if (size != 1 || value[0] == NET_DHCP_MESSAGE_NONE || value[0] > NET_DHCP_MESSAGE_MAX) {
                return OS_EPROTOCOL;
            }
            reply->Type = (enum NetDhcpMessageType)value[0];
            return OS_EOK;
        case __OPTION_SUBNET_MASK:
        case __OPTION_SERVER:
            // Exactly one address.
            if (size != NET_IPV4_SIZE) {
                return OS_EPROTOCOL;
            }
            NetAddressFromIpv4(value, code == __OPTION_SERVER ? &reply->Server : &reply->SubnetMask);
            return OS_EOK;
        case __OPTION_LEASE_TIME:
            if (size != sizeof(uint32_t)) {
                return OS_EPROTOCOL;
            }
            reply->LeaseSeconds = DDKReadBe32(value);
            return OS_EOK;
        case __OPTION_ROUTER:
        case __OPTION_DNS_SERVER:
        case __OPTION_RENEWAL_TIME:
        case __OPTION_REBINDING_TIME:
            __TakeOptionalOption(reply, code, value, size);
            return OS_EOK;
        default:
            return OS_EOK;
    }
}

// Reads the options up to the end option. Each option is a code, a size and
// size bytes of value, except the pad and end options, which are one byte.
// The end option must come before the bytes run out (RFC 2131 section 4.1).
static oserr_t
__ReadOptions(
    _In_    const uint8_t*  data,
    _In_    uint32_t        length,
    _InOut_ NetDhcpReply_t* reply)
{
    uint32_t position = NET_DHCP_OPTIONS_OFFSET;
    uint8_t  code;
    uint8_t  size;
    oserr_t  oserr;

    while (position < length) {
        code = data[position++];
        if (code == __OPTION_PAD) {
            continue;
        }
        if (code == __OPTION_END) {
            return OS_EOK;
        }
        if (position >= length) {
            return OS_EPROTOCOL;
        }
        size = data[position++];
        if (size > length - position) {
            return OS_EPROTOCOL;
        }
        oserr = __TakeOption(reply, code, &data[position], size);
        if (oserr != OS_EOK) {
            return oserr;
        }
        position += size;
    }
    return OS_EPROTOCOL;
}

oserr_t
NetDhcpReadReply(
    _In_  const uint8_t*  data,
    _In_  uint32_t        length,
    _Out_ NetDhcpReply_t* replyOut)
{
    oserr_t oserr;

    // The fixed fields, the cookie and at least the end option.
    if (data == NULL || length <= NET_DHCP_OPTIONS_OFFSET) {
        return OS_EPROTOCOL;
    }
    if (data[__OFFSET_OP] != __OP_REPLY || data[__OFFSET_HTYPE] != __HTYPE_ETHERNET ||
        data[__OFFSET_HLEN] != NET_MAC_SIZE || memcmp(&data[__OFFSET_COOKIE], g_cookie, __COOKIE_SIZE) != 0) {
        return OS_EPROTOCOL;
    }

    memset(replyOut, 0, sizeof(*replyOut));
    replyOut->TransactionId = DDKReadBe32(&data[__OFFSET_XID]);
    NetAddressFromIpv4(&data[__OFFSET_YIADDR], &replyOut->YourAddress);
    memcpy(replyOut->LinkAddress, &data[__OFFSET_CHADDR], NET_MAC_SIZE);

    oserr = __ReadOptions(data, length, replyOut);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (replyOut->Type == NET_DHCP_MESSAGE_NONE) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}
