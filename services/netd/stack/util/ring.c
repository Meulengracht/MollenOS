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
 * Single producer, single consumer queue. See ring.h for the ordering rules.
 */

#include "ring.h"
#include <ddk/utils.h>
#include <stdlib.h>

oserr_t
NetRingInit(
    _Out_ NetRing_t* ring,
    _In_  uint32_t   capacity)
{
    if (ring == NULL || !IsPowerOfTwo(capacity) || capacity > NET_RING_MAX_CAPACITY) {
        return OS_EINVALPARAMS;
    }

    ring->Slots = calloc(capacity, sizeof(uint32_t));
    if (ring->Slots == NULL) {
        ERROR("NET-RING: failed to allocate %u ring slots", capacity);
        return OS_EOOM;
    }
    ring->Capacity = capacity;
    ring->Mask = capacity - 1;
    atomic_init(&ring->Head, 0);
    atomic_init(&ring->Tail, 0);
    return OS_EOK;
}

void
NetRingDestroy(
    _In_ NetRing_t* ring)
{
    free(ring->Slots);
    ring->Slots = NULL;
}

bool
NetRingPush(
    _In_ NetRing_t* ring,
    _In_ uint32_t   value)
{
    // Only this thread writes the tail, so it can be read without ordering.
    uint32_t tail = atomic_load_explicit(&ring->Tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&ring->Head, memory_order_acquire);

    if (tail - head >= ring->Capacity) {
        return false;
    }

    ring->Slots[tail & ring->Mask] = value;
    atomic_store_explicit(&ring->Tail, tail + 1, memory_order_release);
    return true;
}

bool
NetRingPop(
    _In_  NetRing_t* ring,
    _Out_ uint32_t*  valueOut)
{
    // Only this thread writes the head, so it can be read without ordering.
    uint32_t head = atomic_load_explicit(&ring->Head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&ring->Tail, memory_order_acquire);

    if (head == tail) {
        return false;
    }

    *valueOut = ring->Slots[head & ring->Mask];
    atomic_store_explicit(&ring->Head, head + 1, memory_order_release);
    return true;
}

bool
NetRingPeek(
    _In_  NetRing_t* ring,
    _Out_ uint32_t*  valueOut)
{
    uint32_t head = atomic_load_explicit(&ring->Head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&ring->Tail, memory_order_acquire);

    if (head == tail) {
        return false;
    }
    *valueOut = ring->Slots[head & ring->Mask];
    return true;
}

uint32_t
NetRingGetCount(
    _In_ NetRing_t* ring)
{
    uint32_t head = atomic_load_explicit(&ring->Head, memory_order_acquire);
    uint32_t tail = atomic_load_explicit(&ring->Tail, memory_order_acquire);
    return tail - head;
}
