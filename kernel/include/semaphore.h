/* MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 * Synchronization (Semaphore)
 * - Counting semaphores implementation
 */

#ifndef __SEMAPHORE_H__
#define __SEMAPHORE_H__

#include <os/osdefs.h>
#include <os/types/time.h>

typedef struct Semaphore {
	_Atomic(int) Value;
    int          MaxValue;
} Semaphore_t;

#define SEMAPHORE_INIT(Value, MaxValue) { Value, MaxValue }

/* SemaphoreConstruct
 * Constructs an already allocated semaphore and resets
 * it's value to the given initial value */
KERNELAPI void KERNELABI
SemaphoreConstruct(
    _In_ Semaphore_t* Semaphore,
    _In_ int          InitialValue,
    _In_ int          MaximumValue);

/* SemaphoreDestruct
 * Cleans up the semaphore, waking up all sleeper threads
 * to not have dead threads. */
KERNELAPI oserr_t KERNELABI
SemaphoreDestruct(
    _In_ Semaphore_t* Semaphore);

/* SemaphoreWait
 * Waits until a unit of the semaphore is free and takes it. The deadline is
 * an absolute time on the monotonic clock, or NULL to wait without one.
 * Returns OS_EOK when a unit was taken, and OS_ETIMEOUT when the deadline
 * passed first. No unit is taken then. */
KERNELAPI oserr_t KERNELABI
SemaphoreWait(
    _In_ Semaphore_t*   semaphore,
    _In_ OSTimestamp_t* deadline);

/* SemaphoreSignal
 * Signals the semaphore with the given value, default is 1 */
KERNELAPI oserr_t KERNELABI
SemaphoreSignal(
    _In_ Semaphore_t* Semaphore,
    _In_ int          Value);

#endif // !__SEMAPHORE_H__
