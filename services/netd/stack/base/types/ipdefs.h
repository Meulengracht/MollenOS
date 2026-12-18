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
 * The header sizes of the IP families.
 *
 * The output engine checks a payload against the MTU before a frame is built,
 * and the protocol modules build and read the headers. Both need the sizes,
 * and the engine may not include the headers of a protocol module, so the
 * sizes are kept here. This header includes nothing else from netd.
 */

#ifndef __NETD_TYPES_IPDEFS_H__
#define __NETD_TYPES_IPDEFS_H__

// Bytes in an IPv4 header without options, and with the most options.
#define NET_IPV4_MIN_HEADER_SIZE 20
#define NET_IPV4_MAX_HEADER_SIZE 60

// Bytes in the fixed IPv6 header. Extension headers are not counted.
#define NET_IPV6_HEADER_SIZE 40

#endif //!__NETD_TYPES_IPDEFS_H__
