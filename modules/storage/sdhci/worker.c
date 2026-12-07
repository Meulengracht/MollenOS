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
 * SDHCI engine, the controller worker and scheduled work. See worker.h for
 * the two layers (the step function and the job loop) and the locking rule.
 */

#define __TRACE
#include <ddk/time.h>
#include <ddk/utils.h>
#include <os/usched/job.h>
#include <os/usched/usched.h>
#include <errno.h>
#include <time.h>

#include "controller.h"
#include "event.h"
#include "request.h"
#include "tuning.h"
#include "worker.h"

void
SDHCIWorkerInitialize(
    _In_ SDHCIWorker_t* worker)
{
    usched_mtx_init(&worker->Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&worker->Wakeup);
    worker->Work = NULL;
    worker->WakeRequested = false;
    worker->State = SDHCIWorkerNotRunning;
    worker->Job = UUID_INVALID;
}

oserr_t
SDHCIWorkSchedule(
    _In_ SDHCIController_t* controller,
    _In_ SDWork_t*          work,
    _In_ uint32_t           delayUs)
{
    SDHCIWorker_t* worker;
    SDWork_t**     link;

    if (controller == NULL || work == NULL || work->Function == NULL) {
        return OS_EINVALPARAMS;
    }
    worker = &controller->Worker;

    usched_mtx_lock(&worker->Lock);
    if (work->HostScheduled) {
        usched_mtx_unlock(&worker->Lock);
        return OS_EBUSY;
    }

    // The time is read under the lock, so two jobs that schedule with the
    // same delay get due times in the order they took the lock. The item goes
    // behind every item that is due at the same time or earlier, which keeps
    // arrival order among equal due times.
    work->HostDueUs = DDKGetTimeUs(OSTimeSource_MONOTONIC) + delayUs;
    link = &worker->Work;
    while (*link != NULL && (*link)->HostDueUs <= work->HostDueUs) {
        link = &(*link)->HostNext;
    }
    work->HostNext = *link;
    *link = work;
    work->HostScheduled = true;

    // The new item may be due before the time the worker sleeps until.
    worker->WakeRequested = true;
    usched_cnd_notify_one(&worker->Wakeup);
    usched_mtx_unlock(&worker->Lock);
    return OS_EOK;
}

oserr_t
SDHCIWorkCancel(
    _In_ SDHCIController_t* controller,
    _In_ SDWork_t*          work)
{
    SDHCIWorker_t* worker;
    SDWork_t**     link;

    if (controller == NULL || work == NULL) {
        return OS_ENOENT;
    }
    worker = &controller->Worker;

    // Only an item that is still in the list can be cancelled. One whose
    // function has started was removed from the list before the call.
    usched_mtx_lock(&worker->Lock);
    for (link = &worker->Work; *link != NULL; link = &(*link)->HostNext) {
        if (*link == work) {
            *link = work->HostNext;
            work->HostNext = NULL;
            work->HostScheduled = false;
            usched_mtx_unlock(&worker->Lock);
            return OS_EOK;
        }
    }
    usched_mtx_unlock(&worker->Lock);
    return OS_ENOENT;
}

static SDWork_t*
__TakeDueWork(
    _In_ SDHCIWorker_t* worker,
    _In_ uint64_t       nowUs)
{
    SDWork_t* work;

    usched_mtx_lock(&worker->Lock);
    work = worker->Work;
    if (work != NULL && work->HostDueUs <= nowUs) {
        worker->Work = work->HostNext;
        work->HostNext = NULL;
        work->HostScheduled = false;
    } else {
        work = NULL;
    }
    usched_mtx_unlock(&worker->Lock);
    return work;
}

static void
__RunDueWork(
    _In_ SDHCIController_t* controller)
{
    SDWork_t* work;

    // The item left the list before its function runs. The host does not
    // touch it again, so the function may schedule the same item again.
    work = __TakeDueWork(&controller->Worker, DDKGetTimeUs(OSTimeSource_MONOTONIC));
    if (work != NULL) {
        work->Function(work);
    }
}

static void
__AddWorkWake(
    _In_    SDHCIWorker_t* worker,
    _InOut_ SDHCIWake_t*   wake)
{
    usched_mtx_lock(&worker->Lock);
    if (worker->Work != NULL && worker->Work->HostDueUs < wake->AtUs) {
        wake->AtUs = worker->Work->HostDueUs;
    }
    usched_mtx_unlock(&worker->Lock);
}

void
SDHCIWorkerRunOnce(
    _In_  SDHCIController_t* controller,
    _Out_ SDHCIWake_t*       wakeOut)
{
    // Card detect bits first, so a removal ends the accepted request in this
    // step. The request goes next, its deadlines and polling are time
    // critical. Its processing has returned before the work function starts.
    // A saved re-tuning event is turned into a host event in the same step,
    // also while a request runs. A completion in this step still comes
    // first, because events are delivered at the end of the step.
    SDHCICardDetectProcess(controller);
    SDHCIRequestProcess(controller);
    SDHCITuningProcessRetune(controller);
    __RunDueWork(controller);

    // An event goes last, when no completion and no work function is on the
    // stack any more.
    SDHCIEventDeliver(controller);

    // All of them may have changed what is due: a completion can submit the
    // next request, a work function can schedule more work, and more events
    // may wait.
    SDHCIRequestNextWake(controller, wakeOut);
    __AddWorkWake(&controller->Worker, wakeOut);
    if (SDHCIEventPending(controller)) {
        wakeOut->AtUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
        wakeOut->Stall = false;
    }
}

void
SDHCIWorkerWake(
    _In_ SDHCIController_t* controller)
{
    SDHCIWorker_t* worker = &controller->Worker;

    usched_mtx_lock(&worker->Lock);
    worker->WakeRequested = true;
    usched_cnd_notify_one(&worker->Wakeup);
    usched_mtx_unlock(&worker->Lock);
}

// Lock must be held. The loop may only end once no request is accepted,
// because nothing else would deliver its completion.
static bool
__LoopMayEnd(
    _In_ SDHCIController_t* controller)
{
    return controller->Worker.State != SDHCIWorkerRunning && controller->Request.Active == NULL;
}

static void
__SleepUntil(
    _In_ SDHCIController_t* controller,
    _In_ uint64_t           atUs)
{
    SDHCIWorker_t*  worker = &controller->Worker;
    struct timespec until;
    uint64_t        nowUs;
    bool            timed = atUs != SDHCI_WAKE_NEVER;

    // The wake time is kept on the monotonic clock. The condition wait takes
    // a UTC time, so the time left is turned into one here.
    if (timed) {
        nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
        if (usched_deadline_after_us(atUs > nowUs ? atUs - nowUs : 0, &until) != 0) {
            // A wait with no end could miss the wake time, so the worker
            // skips the wait and runs its next pass at once.
            WARNING_ONCE(sdhci_worker_clock, "SDHCI %u: reading the UTC clock for the worker wait failed: errno %i",
                controller->Device->Id, errno);
            return;
        }
    }

    usched_mtx_lock(&worker->Lock);

    // The condition can return without a signal, so the wake request and the
    // state are checked again after each return. A timeout ends the wait.
    while (!worker->WakeRequested && !__LoopMayEnd(controller)) {
        if (!timed) {
            usched_cnd_wait(&worker->Wakeup, &worker->Lock);
        } else if (usched_cnd_timedwait(&worker->Wakeup, &worker->Lock, &until) != 0) {
            break;
        }
    }
    worker->WakeRequested = false;
    usched_mtx_unlock(&worker->Lock);
}

static void
__WaitForNextStep(
    _In_ SDHCIController_t* controller,
    _In_ const SDHCIWake_t* wake)
{
    uint64_t nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    oserr_t  status;

    if (wake->AtUs <= nowUs) {
        return;
    }

    // A stall is at most one SDHCI_POLL_FAST_INTERVAL_US polling interval,
    // too short to be worth waking early for.
    if (wake->Stall) {
        status = DDKStallUs((uint32_t)(wake->AtUs - nowUs));
        if (status != OS_EOK) {
            WARNING("SDHCI %u: worker busy wait failed: %u", controller->Device->Id, status);
        }
        return;
    }
    __SleepUntil(controller, wake->AtUs);
}

static void
__DropScheduledWork(
    _In_ SDHCIController_t* controller)
{
    SDHCIWorker_t* worker = &controller->Worker;
    SDWork_t*      work;
    uint32_t       count = 0;

    usched_mtx_lock(&worker->Lock);
    while (worker->Work != NULL) {
        work = worker->Work;
        worker->Work = work->HostNext;
        work->HostNext = NULL;
        work->HostScheduled = false;
        count++;
    }
    usched_mtx_unlock(&worker->Lock);
    if (count != 0) {
        WARNING("SDHCI %u: worker stopped with %u work items that did not run",
            controller->Device->Id, count);
    }
}

static bool
__LoopShouldEnd(
    _In_ SDHCIController_t* controller)
{
    bool mayEnd;

    usched_mtx_lock(&controller->Worker.Lock);
    mayEnd = __LoopMayEnd(controller);
    usched_mtx_unlock(&controller->Worker.Lock);
    return mayEnd;
}

static void
__WorkerJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    SDHCIController_t* controller = argument;
    SDHCIWake_t        wake;

    // The loop ends through SDHCIWorkerStop, not through job cancellation,
    // so that an accepted request still completes first.
    (void)cancellationToken;
    TRACE("SDHCI %u: worker started", controller->Device->Id);
    while (!__LoopShouldEnd(controller)) {
        SDHCIWorkerRunOnce(controller, &wake);
        __WaitForNextStep(controller, &wake);
    }

    // No event may be delivered once the loop has ended. The debounce work
    // is removed here, so only items the card layer left over are counted.
    SDHCIEventStop(controller);
    __DropScheduledWork(controller);
    TRACE("SDHCI %u: worker stopped", controller->Device->Id);
}

oserr_t
SDHCIWorkerStart(
    _In_ SDHCIController_t* controller)
{
    SDHCIWorker_t* worker;
    uuid_t         job;

    if (controller == NULL) {
        return OS_EINVALPARAMS;
    }
    worker = &controller->Worker;

    // The state is set before the job is queued, so the loop never sees an
    // older state.
    usched_mtx_lock(&worker->Lock);
    if (worker->State != SDHCIWorkerNotRunning) {
        usched_mtx_unlock(&worker->Lock);
        return OS_EBUSY;
    }
    worker->State = SDHCIWorkerRunning;
    usched_mtx_unlock(&worker->Lock);

    job = usched_job_queue(__WorkerJob, controller);
    if (job == UUID_INVALID) {
        ERROR("SDHCI %u: queueing the worker job failed", controller->Device->Id);
        usched_mtx_lock(&worker->Lock);
        worker->State = SDHCIWorkerNotRunning;
        usched_mtx_unlock(&worker->Lock);
        return OS_EOOM;
    }
    worker->Job = job;
    return OS_EOK;
}

oserr_t
SDHCIWorkerStop(
    _In_ SDHCIController_t* controller)
{
    SDHCIWorker_t*        worker;
    enum SDHCIWorkerState previous;
    int                   exitCode;

    if (controller == NULL) {
        return OS_EINVALPARAMS;
    }
    worker = &controller->Worker;

    // The loop job reads the state and never changes it. Only the control
    // job does, here and in SDHCIWorkerStart.
    usched_mtx_lock(&worker->Lock);
    previous = worker->State;
    if (previous == SDHCIWorkerNotRunning) {
        usched_mtx_unlock(&worker->Lock);

        // No loop ran, or it has ended already. Teardown still needs the
        // events stopped, and a second call changes nothing.
        SDHCIEventStop(controller);
        return OS_EOK;
    }
    if (previous == SDHCIWorkerRunning) {
        worker->State = SDHCIWorkerStopping;
        usched_cnd_notify_one(&worker->Wakeup);
    }
    usched_mtx_unlock(&worker->Lock);

    // usched_job_join always stores the job's exit code, so it needs a place
    // for it. A NULL pointer crashes the module. The cleanup job of the
    // module retries a failed stop every second, so only the first failure
    // is logged as an error.
    if (usched_job_join(worker->Job, &exitCode) != 0) {
        if (previous == SDHCIWorkerJoinFailed) {
            TRACE("SDHCI %u: waiting for the worker job to end failed again", controller->Device->Id);
            return OS_EUNKNOWN;
        }
        ERROR("SDHCI %u: waiting for the worker job to end failed", controller->Device->Id);
        usched_mtx_lock(&worker->Lock);
        worker->State = SDHCIWorkerJoinFailed;
        usched_mtx_unlock(&worker->Lock);
        return OS_EUNKNOWN;
    }

    usched_mtx_lock(&worker->Lock);
    worker->State = SDHCIWorkerNotRunning;
    usched_mtx_unlock(&worker->Lock);
    worker->Job = UUID_INVALID;
    return OS_EOK;
}
