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
 */

#ifndef __VALI_ARM64_TIMER_H__
#define __VALI_ARM64_TIMER_H__

#include <os/osdefs.h>

/**
 * @brief Starts the current CPU's physical timer for scheduling.
 *
 * Records the starting counter value and schedules the first interrupt at the
 * initial 50 Hz rate. Preconditions: the CPU's local storage and interrupt
 * interface must already be ready, the timer PPI must already be enabled for
 * this CPU, and the physical counter frequency must be nonzero.
 */
__EXTERN void
Arm64TimerInitializeCore(void);

/**
 * @brief Updates elapsed thread time and runs the scheduler.
 *
 * Preconditions: initialized timer, masked local IRQs, and a recorded interrupt
 * context. Converts elapsed counter ticks to nanoseconds for the scheduler,
 * which may select another thread. Sets the next deadline, or disables the
 * timer when there is no work or wakeup deadline.
 *
 * @param preemptive Nonzero for timer preemption, zero for a yield or scheduling SGI.
 */
__EXTERN void
Arm64TimerAdvance(
    _In_ int preemptive);

#endif //!__VALI_ARM64_TIMER_H__
