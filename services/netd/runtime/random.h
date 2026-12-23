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
 * The random numbers of the stack. A placeholder until Vali has a kernel
 * entropy source.
 *
 * The ephemeral ports of UDP and TCP come from here, and so does the key of
 * the initial sequence numbers of TCP. RFC 6056 and RFC 9293 ask that other
 * hosts cannot guess them. These numbers do not meet that. They come from
 * splitmix64, a small generator by Sebastiano Vigna, over a counter that is
 * seeded once from the clock. Anyone who can guess when netd started, or who
 * sees a few of its ports, can predict the next ones. The source must be
 * replaced by a kernel entropy source once one exists. libc rand() is not
 * used, since its state is shared with every other user in the process.
 *
 * Nothing here takes a lock. A NetRandom_t is used by the stack worker only.
 */

#ifndef __NETD_RUNTIME_RANDOM_H__
#define __NETD_RUNTIME_RANDOM_H__

#include <os/osdefs.h>
#include <stdint.h>

/**
 * @brief The state of one random source: the counter of splitmix64.
 */
typedef struct NetRandom {
    uint64_t State;
} NetRandom_t;

/**
 * @brief Seeds a random source from the wall clock. A clock that cannot be
 * read is logged, and the source then starts from a fixed seed of zero, so it
 * can still be used.
 */
__EXTERN void
NetRandomInit(
    _Out_ NetRandom_t* random);

/**
 * @brief Returns the next random number of a source. Matches NetRandomFn_t
 * (util/random.h), so the runtime passes it to NetCoreConfig_t.Random.
 *
 * @param context The NetRandom_t to draw from.
 */
__EXTERN uint32_t
NetRandomNext(
    _In_ void* context);

#endif //!__NETD_RUNTIME_RANDOM_H__
