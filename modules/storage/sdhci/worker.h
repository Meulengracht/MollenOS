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
 * SDHCI engine, the controller worker and scheduled work.
 *
 * Each controller has one worker. It runs one thing at a time: the
 * processing of the accepted request, one scheduled work function, or one
 * host event. It is built in two layers:
 *
 * - SDHCIWorkerRunOnce does everything that is due now and says when the
 *   next step is due. It never waits, so host tests call it directly with a
 *   fake clock.
 * - A usched job (SDHCIWorkerStart) calls SDHCIWorkerRunOnce in a loop and
 *   waits between steps as it asked: a busy wait during the fast part of a
 *   polled wait (SDHCI_POLL_FAST_PERIOD_US in request.h), otherwise a
 *   condition wait with a timeout. Schedule and the deferred interrupt path
 *   end that wait early with SDHCIWorkerWake.
 *
 * Locking: Lock protects the work list, WakeRequested and State. Schedule may
 * be called from any job, so the list needs it, and the loop reads State
 * while another job stops it. Job is the exception: only the control job,
 * the one that calls SDHCIWorkerStart and SDHCIWorkerStop (main.c), reads or
 * writes it, so it needs no lock. Everything else in the engine is worker
 * only and needs no lock.
 */

#ifndef __SDHCI_WORKER_H__
#define __SDHCI_WORKER_H__

#include <os/osdefs.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>
#include <ddk/sd/host.h>
#include "types.h"

// Wake time that means "only when woken": no request deadline and no work.
#define SDHCI_WAKE_NEVER UINT64_MAX

/**
 * @brief When and how the worker should run its next step.
 */
typedef struct SDHCIWake {
    // Monotonic time in microseconds for the next step. SDHCI_WAKE_NEVER
    // means wait until SDHCIWorkerWake is called.
    uint64_t AtUs;
    // Busy-wait until AtUs instead of sleeping. Set only during the fast part
    // of a polled wait, where the interval is SDHCI_POLL_FAST_INTERVAL_US
    // (request.h).
    bool     Stall;
} SDHCIWake_t;

/**
 * Life of the worker loop.
 */
enum SDHCIWorkerState {
    // No loop job exists: SDHCIWorkerStart has not run, its job could not be
    // queued, or SDHCIWorkerStop has joined the job.
    SDHCIWorkerNotRunning,
    // The loop job is queued or runs.
    SDHCIWorkerRunning,
    // SDHCIWorkerStop has asked the loop to end. The loop ends once no
    // request is accepted, and the stop then joins the job.
    SDHCIWorkerStopping,
    // The join of the ended loop failed. The loop has been asked to end, so
    // the next SDHCIWorkerStop only tries the join again. Kept apart from
    // SDHCIWorkerStopping so the failure is logged once.
    SDHCIWorkerJoinFailed
};

/**
 * @brief Worker state of one controller.
 *
 * Zeroed with the controller and set up by SDHCIWorkerInitialize. Work holds
 * the scheduled items ordered by due time, and among equal due times by the
 * order Schedule was called.
 */
typedef struct SDHCIWorker {
    struct usched_mtx     Lock;
    struct usched_cnd     Wakeup;
    // First scheduled item, linked through SDWork_t.HostNext. Under Lock.
    SDWork_t*             Work;
    // Set by SDHCIWorkerWake, cleared when the loop has seen it. Under Lock.
    bool                  WakeRequested;
    // Under Lock.
    enum SDHCIWorkerState State;
    // The loop job while State is not SDHCIWorkerNotRunning, UUID_INVALID
    // otherwise. Control job only, without the lock (see Locking above).
    uuid_t                Job;
} SDHCIWorker_t;

/**
 * @brief Set up the lock and condition of the worker.
 *
 * The module calls it before SDHCIControllerPrepare, so Schedule works as
 * soon as the host is published, even before the loop runs. Card detect can
 * schedule its debounce work during SDHCIControllerStart. Items scheduled
 * before the loop starts run once it does. Setup, start and stop of the
 * worker are all called by the module (main.c), see controller.h.
 *
 * @param worker Zeroed worker state.
 */
__EXTERN void
SDHCIWorkerInitialize(
    _In_ SDHCIWorker_t* worker);

/**
 * @brief Start the worker loop as a usched job.
 *
 * @param controller Configured controller with its interrupt set up.
 * @return OS_EOK, OS_EBUSY when a loop job exists already (also one that is
 *         stopping), or OS_EOOM when the job could not be queued (logged).
 */
__EXTERN oserr_t
SDHCIWorkerStart(
    _In_ SDHCIController_t* controller);

/**
 * @brief Stop the worker loop and wait for it to end.
 *
 * The loop keeps running while a request is accepted, so the request still
 * completes through its Complete function (stop it first with
 * SDHostOperations_t.Stop to make that quick). When the loop ends, it stops
 * events and card detect (SDHCIEventStop): the event handler is cleared,
 * events not yet delivered are dropped and the debounce work is removed.
 * Work items that are still scheduled then are removed without running.
 * Without a running loop, this call stops the events itself. Call this from
 * a job other than the worker, for example the module's unload path.
 *
 * @param controller Controller whose loop to stop.
 * @return OS_EOK when no loop runs any more, or OS_EUNKNOWN when the join
 *         failed. The first failed join is logged, a retry that fails again
 *         is only traced. The loop stays asked to end, so a retry only joins.
 */
__EXTERN oserr_t
SDHCIWorkerStop(
    _In_ SDHCIController_t* controller);

/**
 * @brief End the worker's current wait early. Any job may call it.
 * @param controller Controller whose worker to wake.
 */
__EXTERN void
SDHCIWorkerWake(
    _In_ SDHCIController_t* controller);

/**
 * @brief Run one worker step. Worker only, never waits.
 *
 * Order: first take the saved card detect bits (SDHCICardDetectProcess),
 * then process the accepted request (take the saved interrupt bits or read
 * the status register when polled, end the request when the card was
 * removed, advance it, check its deadline), then turn a saved re-tuning
 * event into a host event, also while a request runs
 * (SDHCITuningProcessRetune), then run at most one due work item, then
 * deliver at most one host event. Each part runs only after the
 * one before has returned, and the request is not processed again until the
 * next step, so none of them interleave. Running one item per step also
 * means an item that schedules itself with no delay cannot keep other items
 * or the request from running. While events wait, the next step is due at
 * once.
 *
 * @param controller Controller to run.
 * @param wakeOut Receives when the next step is due.
 */
__EXTERN void
SDHCIWorkerRunOnce(
    _In_  SDHCIController_t* controller,
    _Out_ SDHCIWake_t*       wakeOut);

/**
 * @brief Implements SDHostOperations_t.Schedule. See host.h for the contract.
 * Any job may call it.
 */
__EXTERN oserr_t
SDHCIWorkSchedule(
    _In_ SDHCIController_t* controller,
    _In_ SDWork_t*          work,
    _In_ uint32_t           delayUs);

/**
 * @brief Implements SDHostOperations_t.CancelWork. See host.h for the
 * contract. Worker only.
 */
__EXTERN oserr_t
SDHCIWorkCancel(
    _In_ SDHCIController_t* controller,
    _In_ SDWork_t*          work);

#endif //!__SDHCI_WORKER_H__
