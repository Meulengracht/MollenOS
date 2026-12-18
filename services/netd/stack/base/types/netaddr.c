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
 * Address value rules. See netaddr.h.
 */

#include "netaddr.h"
#include <stddef.h>
#include <string.h>

#define __BITS_PER_BYTE 8

// The first byte of every IPv4 loopback address (127.0.0.0/8).
#define __IPV4_LOOPBACK_NETWORK 127

// The longest IPv4 prefix whose subnet has a directed broadcast. A /31 holds
// two hosts and a /32 one, without a broadcast address (RFC 3021).
#define __IPV4_LAST_BROADCAST_PREFIX 30

uint32_t
NetAddressGetSize(
    _In_ enum NetAddressFamily family)
{
    switch (family) {
        case NET_FAMILY_IPV4: return NET_IPV4_SIZE;
        case NET_FAMILY_IPV6: return NET_IPV6_SIZE;
        default:              return 0;
    }
}

uint32_t
NetAddressGetBits(
    _In_ enum NetAddressFamily family)
{
    return NetAddressGetSize(family) * __BITS_PER_BYTE;
}

void
NetAddressFromIpv4(
    _In_  const uint8_t* bytes,
    _Out_ NetAddress_t*  addressOut)
{
    memset(addressOut, 0, sizeof(NetAddress_t));
    addressOut->Family = NET_FAMILY_IPV4;
    memcpy(addressOut->Bytes, bytes, NET_IPV4_SIZE);
}

bool
NetAddressEquals(
    _In_ const NetAddress_t* a,
    _In_ const NetAddress_t* b)
{
    return a->Family == b->Family && a->ZoneId == b->ZoneId &&
           memcmp(a->Bytes, b->Bytes, NET_IPV6_SIZE) == 0;
}

// Addresses compare bytewise, so unused bytes of an IPv4 address must be zero.
bool
NetAddressIsValid(
    _In_ const NetAddress_t* address)
{
    uint32_t i;

    if (address == NULL || NetAddressGetSize(address->Family) == 0 ||
        (address->ZoneId != 0 && !NetAddressNeedsZone(address))) {
        return false;
    }
    for (i = NetAddressGetSize(address->Family); i < NET_IPV6_SIZE; i++) {
        if (address->Bytes[i] != 0) {
            return false;
        }
    }
    return true;
}

bool
NetAddressIsUnspecified(
    _In_ const NetAddress_t* address)
{
    uint32_t i;

    for (i = 0; i < NetAddressGetSize(address->Family); i++) {
        if (address->Bytes[i] != 0) {
            return false;
        }
    }
    return true;
}

bool
NetAddressIsMulticast(
    _In_ const NetAddress_t* address)
{
    if (address->Family == NET_FAMILY_IPV4) {
        return (address->Bytes[0] & 0xF0) == 0xE0;
    }
    return address->Bytes[0] == 0xFF;
}

bool
NetAddressIsLoopback(
    _In_ const NetAddress_t* address)
{
    uint32_t i;

    if (address->Family == NET_FAMILY_IPV4) {
        return address->Bytes[0] == __IPV4_LOOPBACK_NETWORK;
    }
    for (i = 0; i < NET_IPV6_SIZE - 1; i++) {
        if (address->Bytes[i] != 0) {
            return false;
        }
    }
    return address->Bytes[NET_IPV6_SIZE - 1] == 1;
}

bool
NetAddressIsLimitedBroadcast(
    _In_ const NetAddress_t* address)
{
    static const uint8_t broadcast[NET_IPV4_SIZE] = { 255, 255, 255, 255 };

    return address->Family == NET_FAMILY_IPV4 &&
           memcmp(address->Bytes, broadcast, NET_IPV4_SIZE) == 0;
}

// Reads the four bytes of an IPv4 address as one number in host order.
static uint32_t
__Ipv4Value(
    _In_ const NetAddress_t* address)
{
    return ((uint32_t)address->Bytes[0] << 24) | ((uint32_t)address->Bytes[1] << 16) |
           ((uint32_t)address->Bytes[2] << 8) | address->Bytes[3];
}

bool
NetAddressIsDirectedBroadcast(
    _In_ const NetAddress_t* address,
    _In_ const NetAddress_t* member,
    _In_ uint8_t             prefixLength)
{
    uint32_t hostBits;
    uint32_t value;

    if (address->Family != NET_FAMILY_IPV4 || member->Family != NET_FAMILY_IPV4 ||
        prefixLength > __IPV4_LAST_BROADCAST_PREFIX) {
        return false;
    }

    // The host bits are the ones after the prefix. The prefix is at most 30
    // here, so the shift is always below 32.
    hostBits = 0xFFFFFFFFU >> prefixLength;
    value = __Ipv4Value(address);
    return (value & hostBits) == hostBits && (value & ~hostBits) == (__Ipv4Value(member) & ~hostBits);
}

bool
NetAddressIsUnicast(
    _In_ const NetAddress_t* address)
{
    if (NetAddressIsUnspecified(address) || NetAddressIsMulticast(address)) {
        return false;
    }
    return !NetAddressIsLimitedBroadcast(address);
}

enum NetAddressScope
NetAddressGetScope(
    _In_ const NetAddress_t* address)
{
    if (NetAddressIsLoopback(address)) {
        return NET_SCOPE_HOST;
    }
    if (address->Family == NET_FAMILY_IPV4) {
        if (address->Bytes[0] == 169 && address->Bytes[1] == 254) {
            return NET_SCOPE_LINK;
        }
        // 224.0.0.0/24 is the local network control block.
        if (address->Bytes[0] == 224 && address->Bytes[1] == 0 && address->Bytes[2] == 0) {
            return NET_SCOPE_LINK;
        }
        return NET_SCOPE_GLOBAL;
    }
    if (address->Family == NET_FAMILY_IPV6) {
        if (address->Bytes[0] == 0xFE && (address->Bytes[1] & 0xC0) == 0x80) {
            return NET_SCOPE_LINK;
        }
        if (address->Bytes[0] == 0xFF) {
            switch (address->Bytes[1] & 0x0F) {
                case 0x1: return NET_SCOPE_HOST;
                case 0x2: return NET_SCOPE_LINK;
                default:  return NET_SCOPE_GLOBAL;
            }
        }
    }
    return NET_SCOPE_GLOBAL;
}

bool
NetAddressNeedsZone(
    _In_ const NetAddress_t* address)
{
    if (address->Family != NET_FAMILY_IPV6) {
        return false;
    }
    return (address->Bytes[0] == 0xFE && (address->Bytes[1] & 0xC0) == 0x80) ||
           (address->Bytes[0] == 0xFF &&
            ((address->Bytes[1] & 0x0F) == 1 || (address->Bytes[1] & 0x0F) == 2));
}

oserr_t
NetAddressNormalizeZone(
    _InOut_ NetAddress_t* address,
    _In_    uint32_t      zoneId)
{
    if (!NetAddressIsValid(address)) {
        return OS_EINVALPARAMS;
    }
    if (NetAddressNeedsZone(address)) {
        if (zoneId == 0 || (address->ZoneId != 0 && address->ZoneId != zoneId)) {
            return OS_EINVALPARAMS;
        }
        address->ZoneId = zoneId;
    }
    return OS_EOK;
}
