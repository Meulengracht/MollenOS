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
 * Random callback type for the network stack.
 *
 * The stack never reads an entropy source on its own. The runtime or a host
 * test supplies a callback through NetCoreConfig_t, and protocol modules draw
 * numbers through NetModuleServices_t. This keeps tests repeatable.
 */

#ifndef __NETD_UTIL_RANDOM_H__
#define __NETD_UTIL_RANDOM_H__

#include <os/osdefs.h>
#include <stdint.h>

/**
 * @brief Returns a 32-bit random value. All 32 bits should be uniformly
 * distributed. Called on the stack worker.
 *
 * @param context Context pointer supplied with the callback.
 * @return A 32-bit random value.
 */
typedef uint32_t (*NetRandomFn_t)(
    _In_ void* context);

#endif //!__NETD_UTIL_RANDOM_H__
