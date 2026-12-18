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
 * IPv4 and IPv6 address values, and the rules that only need the address
 * itself: validity, scope and interface zones.
 *
 * An address is a plain value. It can be copied and compared without a table.
 * The addresses that are assigned to interfaces are kept in the address table
 * (tables/address.h).
 */

#ifndef __NETD_TYPES_NETADDR_H__
#define __NETD_TYPES_NETADDR_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Address families the stack understands.
 */
enum NetAddressFamily {
    NET_FAMILY_NONE = 0,
    NET_FAMILY_IPV4,
    NET_FAMILY_IPV6
};

#define NET_IPV4_SIZE 4
#define NET_IPV6_SIZE 16

/**
 * @brief A family-tagged address in network byte order.
 */
typedef struct NetAddress {
    enum NetAddressFamily Family;
    // IPv4 uses the first four bytes, and the remaining bytes must be zero.
    uint8_t               Bytes[NET_IPV6_SIZE];
    // The zone of the interface for an address that needs one (see
    // NetAddressNeedsZone), and zero for every other address.
    uint32_t              ZoneId;
} NetAddress_t;

/**
 * @brief How far an address reaches. A smaller scope is only valid on a smaller
 * part of the network: a link scope address means nothing beyond its link, so it
 * needs a zone to tell which link (RFC 4007).
 */
enum NetAddressScope {
    NET_SCOPE_HOST = 1,
    NET_SCOPE_LINK,
    NET_SCOPE_GLOBAL
};

/**
 * @return The number of address bytes of a family (4 or 16), or zero for an
 *         unknown family.
 */
__EXTERN uint32_t
NetAddressGetSize(
    _In_ enum NetAddressFamily family);

/**
 * @return The number of address bits of a family (32 or 128), or zero for an
 *         unknown family. It is the longest prefix an address of the family
 *         can have.
 */
__EXTERN uint32_t
NetAddressGetBits(
    _In_ enum NetAddressFamily family);

/**
 * @brief Makes an IPv4 address value from the four address bytes of a packet.
 * The unused bytes and the zone are set to zero, so the value can be compared
 * with NetAddressEquals.
 *
 * @param bytes      Four address bytes in network byte order.
 * @param addressOut Receives the address.
 */
__EXTERN void
NetAddressFromIpv4(
    _In_  const uint8_t* bytes,
    _Out_ NetAddress_t*  addressOut);

/**
 * @return true if both values are the same address: the same family, the same
 *         bytes and the same zone. Both must be valid (see NetAddressIsValid),
 *         since the unused bytes are compared too.
 */
__EXTERN bool
NetAddressEquals(
    _In_ const NetAddress_t* a,
    _In_ const NetAddress_t* b);

/**
 * @return true if every address byte is zero, which is 0.0.0.0 or the IPv6
 *         address "::". The family must be known.
 */
__EXTERN bool
NetAddressIsUnspecified(
    _In_ const NetAddress_t* address);

/**
 * @return true for an IPv4 address in 224.0.0.0/4 or an IPv6 address in
 *         ff00::/8. The family must be known.
 */
__EXTERN bool
NetAddressIsMulticast(
    _In_ const NetAddress_t* address);

/**
 * @return true for an IPv4 address in 127.0.0.0/8 or the IPv6 address "::1".
 *         A loopback address never leaves the host. The family must be known.
 */
__EXTERN bool
NetAddressIsLoopback(
    _In_ const NetAddress_t* address);

/**
 * @return true for the IPv4 limited broadcast address 255.255.255.255, which
 *         reaches every host on the link and is never forwarded (RFC 919 and
 *         RFC 1122 section 3.3.6). False for every IPv6 address.
 */
__EXTERN bool
NetAddressIsLimitedBroadcast(
    _In_ const NetAddress_t* address);

/**
 * @return true if address is the directed broadcast of the IPv4 subnet that
 *         member belongs to with a prefix of prefixLength bits: it has the
 *         network bits of member and every host bit set (RFC 919). A prefix
 *         of 31 or 32 bits has no directed broadcast (RFC 3021), and neither
 *         has an IPv6 address.
 */
__EXTERN bool
NetAddressIsDirectedBroadcast(
    _In_ const NetAddress_t* address,
    _In_ const NetAddress_t* member,
    _In_ uint8_t             prefixLength);

/**
 * @return true if the address can be the address of one host: it is not
 *         unspecified, not a multicast address and not the IPv4 broadcast
 *         address 255.255.255.255. The family must be known.
 */
__EXTERN bool
NetAddressIsUnicast(
    _In_ const NetAddress_t* address);

/**
 * @return true if the family is known, bytes beyond the family size are zero,
 *         and only an address that needs a zone carries one. A zero zone is
 *         accepted for an address whose interface has not been selected yet.
 */
__EXTERN bool
NetAddressIsValid(
    _In_ const NetAddress_t* address);

/**
 * @return The scope used for source ranking. Loopback addresses and IPv6
 *         interface-local multicast have host scope.
 *         IPv4 link-local (169.254.0.0/16) and IPv6 link-local (fe80::/10)
 *         addresses have link scope, as do IPv4 224.0.0.0/24 and IPv6 link-local
 *         multicast. Everything else is global.
 */
__EXTERN enum NetAddressScope
NetAddressGetScope(
    _In_ const NetAddress_t* address);

/**
 * @return true for IPv6 link-local addresses and interface-local or link-local
 *         multicast. These addresses need an interface zone. Interface-local
 *         multicast has host scope for source ranking, but requires a zone
 *         unlike a loopback address.
 */
__EXTERN bool
NetAddressNeedsZone(
    _In_ const NetAddress_t* address);

/**
 * @brief Checks an address against the zone of a selected interface and fills
 * a missing zone. Addresses that need a zone must use zoneId, and every other
 * address must have a zero ZoneId.
 *
 * @param zoneId Zone of the selected interface. Must be nonzero when the
 *        address needs a zone.
 * @return OS_EOK or OS_EINVALPARAMS for a malformed address, missing interface
 *         zone or conflicting zone. The address is unchanged on failure.
 */
__EXTERN oserr_t
NetAddressNormalizeZone(
    _InOut_ NetAddress_t* address,
    _In_    uint32_t      zoneId);

#endif //!__NETD_TYPES_NETADDR_H__
