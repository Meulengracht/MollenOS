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
 * The size of a processor cache line.
 *
 * Two counters that different threads write must not share a cache line.
 * Otherwise every write of one thread makes the other thread load the line
 * again, although the two never touch the same counter. The queues of the
 * stack keep such counters this many bytes apart.
 */

#ifndef __NETD_UTIL_CACHELINE_H__
#define __NETD_UTIL_CACHELINE_H__

// Bytes in one cache line. 64 is the size on the x86 and ARM processors Vali
// runs on. A processor with a larger line still works, only slower.
#define NET_CACHE_LINE_SIZE 64

#endif //!__NETD_UTIL_CACHELINE_H__
