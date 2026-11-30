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
 * The small link values that other layers carry: the size of a hardware
 * address, the size of an Ethernet header and the link framing of an interface.
 *
 * These are plain values. A packet records the framing it arrived with, and an
 * interface stores its hardware address, without either of them knowing the
 * Ethernet code in link/. This header includes nothing else from netd.
 */

#ifndef __NETD_TYPES_LINKDEFS_H__
#define __NETD_TYPES_LINKDEFS_H__

// Bytes in a hardware (MAC) address.
#define NET_MAC_SIZE 6

// Bytes in an Ethernet II header: the destination address, the source address
// and the 16-bit EtherType. The MTU of an interface does not count them.
#define NET_ETHERNET_HEADER_SIZE (2 * NET_MAC_SIZE + 2)

/**
 * @brief The link framing an interface delivers and expects. Only Ethernet II
 * is supported in this stage.
 */
enum NetLinkFraming {
    NET_LINK_FRAMING_UNKNOWN = 0,
    NET_LINK_FRAMING_ETHERNET
};

#endif //!__NETD_TYPES_LINKDEFS_H__
