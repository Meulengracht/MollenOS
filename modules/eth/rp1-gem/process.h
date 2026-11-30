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
 * Regular work on a controller, run from the module's poll worker and from
 * its interrupt wake-ups: reading the link, emptying the rings, switching
 * the interrupt causes back on, and retrying a teardown that failed. All timing decisions of the
 * driver are made here, so main.c only has to sleep for the time it is told.
 */

#ifndef __RP1_GEM_PROCESS_H__
#define __RP1_GEM_PROCESS_H__

#include <os/osdefs.h>
#include <stdint.h>

DECL_STRUCT(Rp1GemController);

// Time between passes while polling is the only way to find frames.
#define RP1_GEM_POLL_INTERVAL_MS 10U

// Time between passes while the interrupt delivers frames. The pass still
// reads the link, checks for a stalled transmit and a transmitter that
// stopped in front of a waiting frame, and empties the rings in case a
// wake-up got lost.
#define RP1_GEM_MAINTENANCE_INTERVAL_MS 100U

// Time between passes while no controller exists, and so nothing is due.
#define RP1_GEM_IDLE_INTERVAL_MS 100U

// Time before a failed controller teardown is tried again. Each attempt can
// stall in the MAC stop with the adapter lock held, and the steps it runs log
// their own failures. So the wait doubles after every failed attempt, up to
// RP1_GEM_TEARDOWN_RETRY_MAX_INTERVAL_MS.
#define RP1_GEM_TEARDOWN_RETRY_INTERVAL_MS     1000U
#define RP1_GEM_TEARDOWN_RETRY_MAX_INTERVAL_MS 30000U

/**
 * @brief Retry schedule of a teardown that failed, protected by the adapter lock.
 * Failures counts failed attempts in a row and decides how long the next wait
 * is. NextAttempt is the monotonic time in milliseconds (DDKGetTimeMs) before
 * which the poll worker makes no new attempt. Zeroed storage means no attempt
 * has failed yet.
 */
typedef struct Rp1GemTeardownRetry {
    uint64_t NextAttempt;
    uint32_t Failures;
} Rp1GemTeardownRetry_t;

/**
 * @brief Run one pass of the poll worker for a controller.
 * A ready controller gets its PHY link read when that is due, and its rings
 * emptied. A controller that has left RP1_GEM_STATE_READY gets a teardown
 * attempt when one is due.
 * If the pass leaves the controller in RP1_GEM_STATE_DESTROYED, the caller
 * must free it and must not pass it again.
 * @param controller State protected by the adapter lock.
 * @return Milliseconds to wait before the next pass.
 */
__EXTERN uint32_t
Rp1GemControllerProcess(
    _InOut_ Rp1GemController_t* controller);

/**
 * @brief Handle a wake-up from the fast interrupt handler.
 * Resets the event, then calls Rp1GemControllerProcessQueues. If the event
 * arrives after its causes were already taken, the only cost is one extra
 * pass over the rings.
 * @param controller State with a registered interrupt, protected by the adapter lock.
 */
__EXTERN void
Rp1GemControllerProcessInterrupt(
    _InOut_ Rp1GemController_t* controller);

/**
 * @brief Empty both rings, then switch back on the causes the fast handler
 * switched off. The causes are taken first, so one that the handler records
 * while the rings are being emptied is kept for the next call. A DMA bus
 * error (HRESP) faults the session and stays switched off. If switching the
 * causes back on fails, the session is faulted too, because they would
 * otherwise stay silent until the queues restart. Safe to call without an
 * interrupt, where it only empties the rings. Does nothing to the rings once
 * the controller has left RP1_GEM_STATE_READY.
 * @param controller State protected by the adapter lock.
 */
__EXTERN void
Rp1GemControllerProcessQueues(
    _InOut_ Rp1GemController_t* controller);

/**
 * @brief Say how long a ready controller waits between two passes.
 * @param controller State protected by the adapter lock.
 * @return RP1_GEM_MAINTENANCE_INTERVAL_MS with the interrupt, else
 *         RP1_GEM_POLL_INTERVAL_MS.
 */
__EXTERN uint32_t
Rp1GemControllerProcessInterval(
    _In_ const Rp1GemController_t* controller);

/**
 * @brief Try once to tear down the controller, and schedule the next attempt
 * if this one fails. The wait before the next attempt doubles after every
 * failure. Each failure is logged, and so is a success that follows failures.
 * @param controller State protected by the adapter lock.
 * @return OS_EOK once the controller is destroyed and can be freed, otherwise
 *         the error from Rp1GemControllerDestroy.
 */
__EXTERN oserr_t
Rp1GemControllerShutdown(
    _InOut_ Rp1GemController_t* controller);

#endif //!__RP1_GEM_PROCESS_H__
