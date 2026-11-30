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
 * Bounded queue between one producer and one consumer.
 *
 * Only one producer and one consumer may use the queue at any time. A side
 * may move between threads if a lock lets only one of them in at a time, since
 * the lock orders each one after the one before. The bridge relies on that:
 * its callbacks push from whichever job holds the registry lock (see
 * docs/threading.md).
 *
 * The queue carries 32-bit record indices, not data. The records themselves
 * are preallocated by the user of the queue. The producer fills a record and
 * then pushes its index. The release store of the new tail makes the record
 * contents visible to the consumer that reads the tail with acquire ordering.
 * The same holds in the other direction for the head, which tells the producer
 * that a slot can be reused.
 *
 * Both indices only grow and wrap around at 2^32. The distance between them is
 * always computed by unsigned subtraction, which stays correct across the wrap
 * as long as the capacity is below half of the index range. To keep the slot
 * number continuous across the wrap, the capacity must be a power of two.
 */

#ifndef __NETD_UTIL_RING_H__
#define __NETD_UTIL_RING_H__

#include "cacheline.h"
#include <os/osdefs.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

// The largest capacity. It keeps the capacity below half of the index range.
#define NET_RING_MAX_CAPACITY (1u << 30)

/**
 * @brief The queue. Treat all fields as private, except that tests may place
 * Head and Tail near the wrap point before the first push.
 */
typedef struct NetRing {
    // Advanced by the consumer.
    atomic_uint_least32_t Head;
    // The padding keeps the two counters on separate cache lines, so one side
    // does not slow down the other by writing a line the other side keeps
    // reading.
    uint8_t               PadHead[NET_CACHE_LINE_SIZE - sizeof(uint32_t)];
    // Advanced by the producer.
    atomic_uint_least32_t Tail;
    uint8_t               PadTail[NET_CACHE_LINE_SIZE - sizeof(uint32_t)];
    // Capacity, Mask and Slots do not change after NetRingInit.
    uint32_t              Capacity;
    uint32_t              Mask;
    uint32_t*             Slots;
} NetRing_t;

// The counters are kept apart by padding. An alignment requirement would make
// every object that contains a ring need an aligned allocation.
_Static_assert(_Alignof(NetRing_t) <= _Alignof(max_align_t),
               "a ring must not need more alignment than an ordinary allocation gives");

/**
 * @brief Allocates the slots of a queue. This is the only allocation.
 *
 * @param capacity Number of entries. Must be a power of two and at most
 *        NET_RING_MAX_CAPACITY.
 * @return OS_EOK, OS_EINVALPARAMS for a bad capacity or OS_EOOM.
 */
__EXTERN oserr_t
NetRingInit(
    _Out_ NetRing_t* ring,
    _In_  uint32_t   capacity);

/**
 * @brief Frees the slots. The queue must not be in use by any thread.
 */
__EXTERN void
NetRingDestroy(
    _In_ NetRing_t* ring);

/**
 * @brief Adds a value. Only the producer may call this.
 *
 * @return true on success, false if the queue is full, in which case the
 *         queue is unchanged.
 */
__EXTERN bool
NetRingPush(
    _In_ NetRing_t* ring,
    _In_ uint32_t   value);

/**
 * @brief Removes the oldest value. Only the consumer may call this.
 *
 * @return true and the value, or false if the queue is empty.
 */
__EXTERN bool
NetRingPop(
    _In_  NetRing_t* ring,
    _Out_ uint32_t*  valueOut);

/**
 * @brief Reads the oldest value without removing it. Only the consumer may
 * call this. The value stays at the front until it is popped.
 *
 * @return true and the value, or false if the queue is empty.
 */
__EXTERN bool
NetRingPeek(
    _In_  NetRing_t* ring,
    _Out_ uint32_t*  valueOut);

/**
 * @return The number of queued values when the call read them. Called by the
 *         consumer, the true number can only grow afterwards, so the result
 *         is a lower bound. Called by the producer, it can only shrink, so the
 *         result is an upper bound.
 */
__EXTERN uint32_t
NetRingGetCount(
    _In_ NetRing_t* ring);

#endif //!__NETD_UTIL_RING_H__
