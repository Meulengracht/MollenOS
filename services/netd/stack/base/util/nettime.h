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
 * Time values of the network stack.
 *
 * All times are monotonic nanoseconds. The stack never reads a clock by itself.
 * The runtime or a test supplies the current time, which keeps every module
 * deterministic in tests.
 */

#ifndef __NETD_UTIL_NETTIME_H__
#define __NETD_UTIL_NETTIME_H__

#include <stdint.h>

// Means "no deadline" or "never". It is not a valid time.
#define NET_TIME_NONE UINT64_MAX

// The number of nanoseconds in one second.
#define NET_NANOSECONDS_PER_SECOND 1000000000ULL

#endif //!__NETD_UTIL_NETTIME_H__
