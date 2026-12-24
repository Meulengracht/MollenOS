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
 * The registry lock and its statistics.
 *
 * One plain usched mutex (g_lock) protects the table of ports and every
 * adapter session. The registry worker is the stack worker while it reads a driver
 * message (NetworkAdapterRegistryRunMessage) or visits the ports at the end of a
 * pass (NetworkAdapterRegistryEndPass). All other callers take the lock with
 * NetworkAdapterRegistryLock and give it back with
 * NetworkAdapterRegistryUnlock. The registry worker uses
 * NetworkAdapterRegistryLockWorker and NetworkAdapterRegistryUnlockWorker
 * to visit a port, so its hold time is measured. To read a message it uses
 * NetworkAdapterRegistryLockScan, which measures nothing, because the message is
 * part of a pass that is measured. The packet calls of the stack run on the stack
 * worker too, but they are no part of the registry, so they count as callers.
 * g_lockStats counts the waits and hold times, and is only changed or read with
 * g_lock held.
 *
 * Only the registry files call these functions. The lock is not recursive,
 * so a function that already holds it must not take it again.
 * NetworkAdapterRegistryLockInitialize must run before any other function
 * here takes the lock.
 */

#include <os/usched/mutex.h>
#include <string.h>
#include <time.h>

#include "registry-private.h"

static struct usched_mtx                 g_lock;
// Protected by g_lock.
static NetworkAdapterRegistryLockStats_t g_lockStats;

uint64_t
NetworkAdapterRegistryMonotonicNanoseconds(void)
{
    struct timespec time;

    if (timespec_get(&time, TIME_MONOTONIC) == 0) {
        return 0;
    }
    return (uint64_t)time.tv_sec * NSEC_PER_SEC + (uint64_t)time.tv_nsec;
}

void
NetworkAdapterRegistryLock(void)
{
    uint64_t start;
    uint64_t waited;

    if (usched_mtx_trylock(&g_lock) == 0) {
        g_lockStats.Taken++;
        return;
    }

    start = NetworkAdapterRegistryMonotonicNanoseconds();
    usched_mtx_lock(&g_lock);
    waited = NetworkAdapterRegistryMonotonicNanoseconds() - start;
    g_lockStats.Taken++;
    g_lockStats.Contended++;
    g_lockStats.WaitTotalNanoseconds += waited;
    if (waited > g_lockStats.WaitMaxNanoseconds) {
        g_lockStats.WaitMaxNanoseconds = waited;
    }
}

void
NetworkAdapterRegistryUnlock(void)
{
    usched_mtx_unlock(&g_lock);
}

bool
NetworkAdapterRegistryLockScan(void)
{
    if (usched_mtx_trylock(&g_lock) == 0) {
        return true;
    }
    usched_mtx_lock(&g_lock);
    return false;
}

uint64_t
NetworkAdapterRegistryLockWorker(
    _In_ uint64_t lastReading)
{
    if (lastReading != 0 && usched_mtx_trylock(&g_lock) == 0) {
        return lastReading;
    }

    usched_mtx_lock(&g_lock);
    return NetworkAdapterRegistryMonotonicNanoseconds();
}

uint64_t
NetworkAdapterRegistryUnlockWorker(
    _In_ uint64_t acquiredAt)
{
    uint64_t releasedAt = NetworkAdapterRegistryMonotonicNanoseconds();
    uint64_t held = releasedAt - acquiredAt;

    g_lockStats.WorkerSections++;
    g_lockStats.WorkerHoldTotalNanoseconds += held;
    if (held > g_lockStats.WorkerHoldMaxNanoseconds) {
        g_lockStats.WorkerHoldMaxNanoseconds = held;
    }
    usched_mtx_unlock(&g_lock);
    return releasedAt;
}

void
NetworkAdapterRegistryLockInitialize(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
}

void
NetworkAdapterRegistryGetLockStats(
    _Out_ NetworkAdapterRegistryLockStats_t* statsOut)
{
    memset(statsOut, 0, sizeof(*statsOut));
    if (!NetworkAdapterRegistryIsInitialized()) {
        return;
    }
    NetworkAdapterRegistryLock();
    *statsOut = g_lockStats;
    NetworkAdapterRegistryUnlock();
}
