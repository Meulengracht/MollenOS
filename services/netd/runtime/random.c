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
 * The placeholder random source. See random.h for why its numbers can be
 * guessed.
 */

#include "random.h"
#include "../stack/base/util/nettime.h"
#include <ddk/utils.h>
#include <time.h>

// The constants of splitmix64, which turns a counter into well mixed 64-bit
// values.
#define __SPLITMIX_INCREMENT 0x9E3779B97F4A7C15ULL
#define __SPLITMIX_MULTIPLY1 0xBF58476D1CE4E5B9ULL
#define __SPLITMIX_MULTIPLY2 0x94D049BB133111EBULL

void
NetRandomInit(
    _Out_ NetRandom_t* random)
{
    struct timespec now;

    // The monotonic clock of the runtime would serve as well, but
    // TIME_MONOTONIC is a Vali extension that the host builds of this file do
    // not have.
    if (timespec_get(&now, TIME_UTC) != TIME_UTC) {
        WARNING("NET-RANDOM: reading the clock for the seed failed, the numbers start from a fixed seed");
        random->State = 0;
        return;
    }
    random->State = (uint64_t)now.tv_sec * NET_NANOSECONDS_PER_SECOND + (uint64_t)now.tv_nsec;
}

uint32_t
NetRandomNext(
    _In_ void* context)
{
    NetRandom_t* random = context;
    uint64_t     value;

    random->State += __SPLITMIX_INCREMENT;
    value = random->State;
    value = (value ^ (value >> 30)) * __SPLITMIX_MULTIPLY1;
    value = (value ^ (value >> 27)) * __SPLITMIX_MULTIPLY2;
    value ^= value >> 31;
    // The high bits are the best mixed.
    return (uint32_t)(value >> 32);
}
