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
 * Fixed-capacity timer queue.
 *
 * The queue never reads a clock. The caller passes the current time to every
 * operation that needs it, which keeps the queue deterministic in tests. All
 * times are monotonic nanoseconds (see nettime.h). NET_TIME_NONE can never be
 * used as a real deadline.
 */

#ifndef __NETD_UTIL_TIMER_H__
#define __NETD_UTIL_TIMER_H__

#include "nettime.h"
#include <os/osdefs.h>

/**
 * @brief Identifies a scheduled timer. The generation changes every time the
 * record is reused, so a stale reference never cancels a newer timer. Zero is
 * invalid.
 */
typedef struct NetTimerRef {
    uint32_t Slot;
    uint64_t Generation;
} NetTimerRef_t;

/**
 * @brief What happens when a timer expires.
 */
typedef struct NetTimerEvent {
    // Who the event is for. In the stack it is the number a protocol module
    // got when it was added, and the stack hands the event to that module.
    uint32_t Module;
    // Free for the module, for example to tell a retry from an expiry.
    uint32_t Kind;
    // TargetId and TargetGeneration name the object the event is for, for
    // example a connection and the generation of its state. The handler must
    // check that the target generation still matches before it acts, because
    // the target may have been destroyed while the timer was waiting.
    uint64_t TargetId;
    uint64_t TargetGeneration;
} NetTimerEvent_t;

typedef struct NetTimerQueue NetTimerQueue_t;

/**
 * @brief Allocates a queue with room for capacity timers.
 *
 * @return OS_EOK, OS_EINVALPARAMS for zero capacity or OS_EOOM.
 */
__EXTERN oserr_t
NetTimerQueueCreate(
    _In_  uint32_t          capacity,
    _Out_ NetTimerQueue_t** queueOut);

/**
 * @brief Frees a queue and every timer in it. Pending timers never fire. A
 *        NULL queue is ignored.
 */
__EXTERN void
NetTimerQueueDestroy(
    _In_ NetTimerQueue_t* queue);

/**
 * @brief Schedules an event. Timers with the same deadline expire in the order
 * they were scheduled.
 *
 * @param deadline Absolute time in nanoseconds. NET_TIME_NONE is not allowed.
 * @return OS_EOK, OS_EINVALPARAMS, OS_EBUSY if the queue is full, or
 *         OS_EOVERFLOW if the ordering counter is used up.
 */
__EXTERN oserr_t
NetTimerSchedule(
    _In_  NetTimerQueue_t*       queue,
    _In_  uint64_t               deadline,
    _In_  const NetTimerEvent_t* event,
    _Out_ NetTimerRef_t*         refOut);

/**
 * @brief Moves a timer to a new deadline. The entry is repositioned in place,
 * so repeatedly updating one timer leaves nothing stale behind. The timer
 * counts as scheduled now for ordering among equal deadlines.
 *
 * @return OS_EOK, OS_EINVALPARAMS or OS_ENOENT if the timer is no longer
 *         pending (expired or cancelled).
 */
__EXTERN oserr_t
NetTimerUpdate(
    _In_ NetTimerQueue_t*     queue,
    _In_ const NetTimerRef_t* ref,
    _In_ uint64_t             deadline);

/**
 * @brief Removes a pending timer. Returns OS_ENOENT if it already expired or
 * was cancelled, which is not an error for most callers.
 */
__EXTERN oserr_t
NetTimerCancel(
    _In_ NetTimerQueue_t*     queue,
    _In_ const NetTimerRef_t* ref);

/**
 * @brief Removes the earliest timer if it is due, and returns its event. The
 * timer is gone before the event is returned, so the handler is free to
 * schedule the same timer again.
 *
 * @param now Current time. A timer is due if its deadline is at or before now.
 * @return OS_EOK, or OS_ENOENT if nothing is due.
 */
__EXTERN oserr_t
NetTimerPopExpired(
    _In_  NetTimerQueue_t* queue,
    _In_  uint64_t         now,
    _Out_ NetTimerEvent_t* eventOut);

/**
 * @return The deadline of the earliest timer, or NET_TIME_NONE if none is pending.
 */
__EXTERN uint64_t
NetTimerGetNextDeadline(
    _In_ NetTimerQueue_t* queue);

/**
 * @return The number of pending timers.
 */
__EXTERN uint32_t
NetTimerGetCount(
    _In_ NetTimerQueue_t* queue);

#endif //!__NETD_UTIL_TIMER_H__
