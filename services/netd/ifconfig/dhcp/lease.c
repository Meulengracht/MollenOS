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
 * Validation and timestamp computation of DHCPv4 leases.
 */

#include "client-private.h"
#include <ddk/utils.h>
#include <string.h>

#define __IPV4_FORMAT        "%u.%u.%u.%u"
#define __IPV4_ARGS(address) (address)->Bytes[0], (address)->Bytes[1], (address)->Bytes[2], (address)->Bytes[3]

// Converts a non-zero, contiguous IPv4 subnet mask to a prefix length.
// Returns OS_EPROTOCOL for an all-zero mask (0.0.0.0) or a mask with
// non-contiguous set bits.
static oserr_t
__PrefixOfMask(
    _In_  const NetAddress_t* mask,
    _Out_ uint8_t*            prefixOut)
{
    uint32_t value = ((uint32_t)mask->Bytes[0] << 24) | ((uint32_t)mask->Bytes[1] << 16) |
                     ((uint32_t)mask->Bytes[2] << 8) | mask->Bytes[3];
    uint8_t  prefix = 0;

    while (prefix < 32 && (value & 0x80000000U) != 0) {
        value <<= 1;
        prefix++;
    }
    if (prefix == 0 || value != 0) {
        return OS_EPROTOCOL;
    }
    *prefixOut = prefix;
    return OS_EOK;
}

// Returns the classful prefix length (RFC 791) when a DHCP reply omits option
// 1 (subnet mask), or OS_EPROTOCOL for class D or E addresses.
static oserr_t
__PrefixOfClass(
    _In_  const NetAddress_t* address,
    _Out_ uint8_t*            prefixOut)
{
    if (address->Bytes[0] < 128) {
        *prefixOut = 8;
    } else if (address->Bytes[0] < 192) {
        *prefixOut = 16;
    } else if (address->Bytes[0] < 224) {
        *prefixOut = 24;
    } else {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

// Returns true if address is a unicast, non-loopback IPv4 address.
bool
NetDhcpIsHostAddress(
    _In_ const NetAddress_t* address)
{
    return address->Family == NET_FAMILY_IPV4 && NetAddressIsUnicast(address) && !NetAddressIsLoopback(address);
}

// Fills in the times of a lease that started at start. T1 and T2 default to
// half and seven eighths of the lease (RFC 2131 section 4.4.5). Returns
// OS_EOK, or OS_EPROTOCOL for T1 after T2 or T2 after the end of the lease.
static oserr_t
__MakeLeaseTimes(
    _In_    const NetDhcpReply_t* reply,
    _In_    uint64_t              start,
    _InOut_ NetDhcpLease_t*       lease)
{
    uint64_t seconds = reply->LeaseSeconds;
    uint64_t renew = reply->RenewSeconds != 0 ? reply->RenewSeconds : seconds / 2;
    uint64_t rebind = reply->RebindSeconds != 0 ? reply->RebindSeconds : seconds * 7 / 8;

    if (reply->LeaseSeconds == NET_DHCP_INFINITE_LEASE) {
        lease->RenewAt = NET_DHCP_TIME_NONE;
        lease->RebindAt = NET_DHCP_TIME_NONE;
        lease->ExpiresAt = NET_DHCP_TIME_NONE;
        return OS_EOK;
    }
    if (renew > rebind || rebind > seconds) {
        return OS_EPROTOCOL;
    }

    // start is far below 2^63 nanoseconds, and 2^32 seconds are below 2^62,
    // so the sums cannot wrap around.
    lease->RenewAt = start + renew * NET_DHCP_NANOSECONDS_PER_SECOND;
    lease->RebindAt = start + rebind * NET_DHCP_NANOSECONDS_PER_SECOND;
    lease->ExpiresAt = start + seconds * NET_DHCP_NANOSECONDS_PER_SECOND;
    return OS_EOK;
}

// Validates a DHCP ACK and computes lease timestamps relative to the first
// REQUEST time (start). Returns OS_EOK, or OS_EPROTOCOL for an unusable ACK
// (see NET_DHCP_DROP_UNUSABLE).
oserr_t
NetDhcpMakeLease(
    _In_  const NetDhcpReply_t* reply,
    _In_  uint64_t              start,
    _Out_ NetDhcpLease_t*       leaseOut)
{
    oserr_t oserr;

    memset(leaseOut, 0, sizeof(*leaseOut));
    if (reply->LeaseSeconds == 0 || !NetDhcpIsHostAddress(&reply->YourAddress) ||
        !NetDhcpIsHostAddress(&reply->Server)) {
        return OS_EPROTOCOL;
    }
    if (reply->Router.Family != NET_FAMILY_NONE && !NetDhcpIsHostAddress(&reply->Router)) {
        return OS_EPROTOCOL;
    }

    if (reply->SubnetMask.Family != NET_FAMILY_NONE) {
        oserr = __PrefixOfMask(&reply->SubnetMask, &leaseOut->PrefixLength);
    } else {
        WARNING("NET-DHCP: the lease of " __IPV4_FORMAT " has no subnet mask, so its class gives the prefix",
                __IPV4_ARGS(&reply->YourAddress));
        oserr = __PrefixOfClass(&reply->YourAddress, &leaseOut->PrefixLength);
    }
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __MakeLeaseTimes(reply, start, leaseOut);
    if (oserr != OS_EOK) {
        return oserr;
    }

    leaseOut->Address = reply->YourAddress;
    leaseOut->Server = reply->Server;
    leaseOut->Router = reply->Router;
    memcpy(leaseOut->DnsServers, reply->DnsServers, sizeof(leaseOut->DnsServers));
    leaseOut->DnsServerCount = reply->DnsServerCount;
    return OS_EOK;
}
