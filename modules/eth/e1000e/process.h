/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Regular work on a controller: reading the link, emptying the rings, and
 * retrying a teardown that failed. It runs from the poll worker of the module,
 * and after an interrupt from the module loop. All timing decisions of the
 * driver are made here, so main.c only has to sleep for the time it is told.
 */

#ifndef __E1000E_PROCESS_H__
#define __E1000E_PROCESS_H__

#include <os/osdefs.h>
#include <stdint.h>

DECL_STRUCT(E1000eController);

// Time between two passes over a ready controller without an interrupt. Polling
// is then the only way the driver finds received and sent frames.
#define E1000E_POLL_INTERVAL_MS 10U

// Time between two passes over a ready controller with an interrupt. The pass
// reads the link when that is due, looks for a stalled transmit, and empties
// the rings in case a wake-up was lost.
#define E1000E_MAINTENANCE_INTERVAL_MS 100U

// Time between two passes while no controller is ready. The work of such a
// pass is due less often. A short pass lets the worker notice a new controller
// and an unload soon.
#define E1000E_IDLE_INTERVAL_MS 100U

// Time before a failed controller teardown is tried again. Each attempt can
// wait for the card with the adapter lock held, and the steps it runs log
// their own failures. So the wait doubles after every failed attempt, up to
// E1000E_TEARDOWN_RETRY_MAX_INTERVAL_MS.
#define E1000E_TEARDOWN_RETRY_INTERVAL_MS     1000U
#define E1000E_TEARDOWN_RETRY_MAX_INTERVAL_MS 30000U

/**
 * @brief Retry schedule of a teardown that failed, protected by the adapter lock.
 * Failures counts failed attempts in a row and decides how long the next wait
 * is. NextAttempt is the monotonic time in milliseconds (DDKGetTimeMs) before
 * which the poll worker makes no new attempt. Zeroed storage means no attempt
 * has failed yet.
 */
typedef struct E1000eTeardownRetry {
    uint64_t NextAttempt;
    uint32_t Failures;
} E1000eTeardownRetry_t;

/**
 * @brief Run one pass of the poll worker for a controller.
 * A ready controller gets the causes handled that happened since the last pass:
 * its link is read after a change and when that is due, its rings are emptied,
 * and its interrupt is switched on again. A controller that has left E1000E_STATE_READY gets a teardown
 * attempt when one is due. Nothing is done with one in
 * E1000E_STATE_ABANDONED.
 * If the pass leaves the controller in E1000E_STATE_DESTROYED, the caller
 * must free it and must not pass it again.
 * @param controller State protected by the adapter lock.
 * @return Longest time in milliseconds to wait before the next pass.
 */
__EXTERN uint32_t
E1000eControllerProcess(
    _InOut_ E1000eController_t* controller);

/**
 * @brief Handle a wake-up from the fast handler. Does the same work as a pass
 * over a ready controller. For any other controller only the event is reset.
 * @param controller State with an open event descriptor, protected by the
 *                   adapter lock.
 */
__EXTERN void
E1000eControllerProcessInterrupt(
    _InOut_ E1000eController_t* controller);

/**
 * @brief Try once to tear down the controller, and schedule the next attempt
 * if this one fails. The wait before the next attempt doubles after every
 * failure. Each failure is logged, and so is a success that follows failures.
 * No attempt is scheduled for a controller that ends in
 * E1000E_STATE_ABANDONED.
 * @param controller State protected by the adapter lock.
 * @return OS_EOK once the controller is destroyed and can be freed, otherwise
 *         the error from E1000eControllerDestroy.
 */
__EXTERN oserr_t
E1000eControllerShutdown(
    _InOut_ E1000eController_t* controller);

#endif //!__E1000E_PROCESS_H__
