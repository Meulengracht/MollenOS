/**
 * Copyright 2026, Philip Meulengracht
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
 * bcm-display render wait job (R8 of docs/display-render-wait-design.md).
 * While display-common holds a present that waits for rendering, the job
 * waits on the Changes word of the present's progress record with an
 * asynchronous futex wait, and wakes the worker when the graphics service
 * woke the word or the present's deadline passed. The worker then checks the
 * held present (BcmDisplayServiceStep) as before. While the job works, the
 * worker does not poll held presents. After a failed futex call the job
 * stops waiting, and the worker polls every BCM_DISPLAY_POLL_FRAMES again.
 *
 * One round:
 * 1. The worker steps with a present held and calls
 *    BcmDisplayRenderWaitStepped: the job goes from Idle to Looking.
 * 2. The job reads the source, the Changes value of display-common's last
 *    reading and the deadline (DisplayServiceRenderWaiting) under
 *    ModuleLock, and goes to Waiting.
 * 3. It drops ModuleLock and waits on the word with that value. The kernel
 *    compares the word with the value before it queues the wait, so a change
 *    between the worker's reading and the wait returns at once.
 * 4. It takes ModuleLock again, goes back to Idle and wakes the worker.
 *    When the module itself woke the word (below), the job looks again
 *    instead, and the worker is not woken.
 *
 * Ending a wait, and why no record is waited on after it is gone:
 * - The job takes nothing it read under ModuleLock past the unlock except
 *   the record's address, the value, the deadline and a copy of the image
 *   and graphics device numbers for its log lines. After the wait it looks
 *   at the source again only through display-common.
 * - Before a record is released (__ReleaseRecord in render.c),
 *   BcmDisplayRenderWaitForget clears Source and wakes the word when the job
 *   waits on that record. The record is still mapped at that moment.
 * - The worker wakes the word when the held present it stepped is no longer
 *   the one the job waits for (BcmDisplayRenderWaitStepped).
 * - The unload sets Stopping, wakes the word and joins the job
 *   (BcmDisplayRenderWaitStop).
 * The module has one execution unit and a job runs until it waits, so no
 * release can run between the unlock in step 3 and the moment the kernel
 * queued the wait, with one exception. When the async queue of the job has
 * no room for a wait record, the kernel queues the wait from a forked
 * thread a little later (FutexWait in kernel/sync/futex.c). A wake of the
 * module in that window finds no waiter. The wait then ends at the
 * present's deadline, or, when the record was released and its mapping is
 * gone, with an error, after which the job only looks again.
 *
 * The job's own file keeps the setup job of render.c and this job apart:
 * each has its own state, its own lock rules and its own unload step.
 */

#include <ddk/utils.h>
#include <internal/_tls.h>

#include "device.h"

// The first words of every log line about the record the job waits on.
#define __WAIT_FORMAT "bcm-display: render wait for image %u of session %u, graphics device %u: "
#define __WAIT_ARGS(name) (name)->Image.ImageSlot, (name)->Image.SessionSlot, (name)->GraphicsDeviceId

/**
 * What the job keeps of a source for its log lines. It is copied under
 * ModuleLock, because the source may be freed while the job waits.
 */
struct __WaitName {
    struct DisplayImageKey Image;
    uuid_t                 GraphicsDeviceId;
};

static struct __WaitName
__NameOf(
    _In_ const struct BcmDisplayRenderSource* source)
{
    return (struct __WaitName) { .Image = source->Image, .GraphicsDeviceId = source->GraphicsDeviceId };
}

/** Wakes the worker, once the module set it up. */
static void
__WakeWorker(
    _In_ struct BcmDisplayDevice* device)
{
    if (device->WakeWorker != NULL) {
        device->WakeWorker();
    }
}

/**
 * @brief Stops the futex wait for good after a failed call. The worker polls
 * held presents from now on, so no image waits longer than with the poll.
 * Logs once, as the state Failed is only left for Stopping. A job that
 * stops keeps Stopping, or its loop would never end and the unload would
 * wait for ever. While it stops, at most one call can fail: Stepped and the
 * end of a wait do nothing then, and Forget clears Source after its wake.
 */
static void
__Fail(
    _In_ struct BcmDisplayDevice* device,
    _In_ const struct __WaitName* name,
    _In_ const char*              call,
    _In_ oserr_t                  status)
{
    if (device->RenderWait.State == BcmDisplayRenderWaitFailed) {
        return;
    }
    ERROR(__WAIT_FORMAT "%s failed: %u, the worker polls held presents every %llu ms from now on",
          __WAIT_ARGS(name), call, status,
          (unsigned long long)(BcmDisplayServiceFramesNs(device, BCM_DISPLAY_POLL_FRAMES) / NSEC_PER_MSEC));
    if (device->RenderWait.State != BcmDisplayRenderWaitStopping) {
        device->RenderWait.State = BcmDisplayRenderWaitFailed;
    }
}

/**
 * @brief Wakes the word of the record the job waits on, so the job looks
 * again. The record must still be mapped. OS_ENOENT means that no wait is
 * queued in the kernel, which is fine: the job then looks again on its own.
 * A failure ends the futex wait for good (__Fail).
 */
static void
__WakeJob(
    _In_ struct BcmDisplayDevice*             device,
    _In_ const struct BcmDisplayRenderSource* source,
    _In_ const char*                          call)
{
    struct __WaitName name = __NameOf(source);
    oserr_t           status;

    status = BcmDisplayRecordWake(source->Record);
    if (status != OS_EOK && status != OS_ENOENT) {
        __Fail(device, &name, call, status);
    }
}

void
BcmDisplayRenderWaitInitialize(
    _In_ struct BcmDisplayDevice* device)
{
    usched_cnd_init(&device->RenderWait.Changed);
    device->RenderWait.State = BcmDisplayRenderWaitIdle;
    device->RenderWait.Source = NULL;
    device->RenderWait.Deadline = 0;
    device->RenderWait.WakeNote = BcmDisplayRecordWakeNotLogged;
}

/**
 * @brief Handles the end of one futex wait, under ModuleLock. The job wakes
 * the worker when the record changed or was woken by the graphics service,
 * when the deadline passed and when the wait failed. It looks again without
 * the worker when the module itself ended the wait.
 */
static void
__WaitEnded(
    _In_ struct BcmDisplayDevice* device,
    _In_ const struct __WaitName* name,
    _In_ oserr_t                  status)
{
    struct BcmDisplayRenderWaitJob* job = &device->RenderWait;

    // The unload ended the wait.
    if (job->State == BcmDisplayRenderWaitStopping) {
        return;
    }

    // The record was released while the job waited, so its present is gone
    // and the job only looks again. This comes before the status: when the
    // kernel queued the wait late (see the head comment), the wait may end
    // with an error such as OS_ENOENT because the mapping is gone. That is
    // no fault of the futex path and must not end it. A failed wake of the
    // release already moved the job to Failed, and the worker must then
    // start its poll.
    if (job->Source == NULL) {
        if (job->State == BcmDisplayRenderWaitFailed) {
            __WakeWorker(device);
        } else {
            job->State = BcmDisplayRenderWaitLooking;
        }
        return;
    }
    if (status != OS_EOK && status != OS_EINTERRUPTED && status != OS_ETIMEOUT) {
        __Fail(device, name, "waiting on the progress record", status);
    }

    // A failed call of the job or of a module wake: the worker must start
    // its poll now.
    if (job->State == BcmDisplayRenderWaitFailed) {
        __WakeWorker(device);
        return;
    }

    // The worker stepped and asked for a new look. That needs no worker.
    if (job->State == BcmDisplayRenderWaitLooking) {
        return;
    }

    // Only the graphics service wakes a record the module did not wake
    // itself, so OS_EOK here shows that the futex path works.
    if (status == OS_EOK && job->WakeNote == BcmDisplayRecordWakeNotLogged) {
        NOTICE(__WAIT_FORMAT "a wake of the progress record ended the wait, held presents follow "
               "the record from now on", __WAIT_ARGS(name));
        job->WakeNote = BcmDisplayRecordWakeLogged;
    }
    job->State = BcmDisplayRenderWaitIdle;
    __WakeWorker(device);
}

void
BcmDisplayRenderWaitNext(
    _In_ struct BcmDisplayDevice* device)
{
    struct BcmDisplayRenderWaitJob* job = &device->RenderWait;
    const GraphicsProgressRecord_t* record;
    struct DisplayRenderWait        wait;
    struct __WaitName               name;
    oserr_t                         status;

    usched_mtx_lock(device->ModuleLock);
    if (job->State != BcmDisplayRenderWaitLooking) {
        usched_mtx_unlock(device->ModuleLock);
        return;
    }
    if (device->Display == NULL || !DisplayServiceRenderWaiting(device->Display, &wait)) {
        job->State = BcmDisplayRenderWaitIdle;
        usched_mtx_unlock(device->ModuleLock);
        return;
    }

    // display-common has not seen this present yet, and its deadline starts
    // at the worker's first check. The worker runs at once, and its step
    // makes the job look again.
    if (wait.Deadline == 0) {
        job->State = BcmDisplayRenderWaitIdle;
        __WakeWorker(device);
        usched_mtx_unlock(device->ModuleLock);
        return;
    }

    job->State = BcmDisplayRenderWaitWaiting;
    job->Source = wait.Source;
    job->Deadline = wait.Deadline;
    record = job->Source->Record;
    name = __NameOf(job->Source);
    usched_mtx_unlock(device->ModuleLock);

    // No lock is held while the job waits, and the source is not touched:
    // only the record's address, display-common's value and the deadline
    // are used (see the head comment).
    status = BcmDisplayRecordWait(record, wait.Changes, wait.Deadline, __tls_current()->async_context);

    usched_mtx_lock(device->ModuleLock);
    __WaitEnded(device, &name, status);
    job->Source = NULL;
    job->Deadline = 0;
    usched_mtx_unlock(device->ModuleLock);
}

void
BcmDisplayRenderWaitJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct BcmDisplayDevice* device = argument;

    // The unload ends the job with BcmDisplayRenderWaitStop.
    (void)cancellationToken;
    usched_mtx_lock(device->ModuleLock);
    while (device->RenderWait.State != BcmDisplayRenderWaitStopping) {
        if (device->RenderWait.State != BcmDisplayRenderWaitLooking) {
            usched_cnd_wait(&device->RenderWait.Changed, device->ModuleLock);
            continue;
        }
        usched_mtx_unlock(device->ModuleLock);
        BcmDisplayRenderWaitNext(device);
        usched_mtx_lock(device->ModuleLock);
    }
    usched_mtx_unlock(device->ModuleLock);
}

void
BcmDisplayRenderWaitStepped(
    _In_ struct BcmDisplayDevice* device)
{
    struct BcmDisplayRenderWaitJob* job = &device->RenderWait;
    struct DisplayRenderWait        wait;
    bool                            held;

    if (job->State != BcmDisplayRenderWaitIdle && job->State != BcmDisplayRenderWaitWaiting) {
        return;
    }
    held = device->Display != NULL && DisplayServiceRenderWaiting(device->Display, &wait);
    if (job->State == BcmDisplayRenderWaitIdle) {
        if (held) {
            job->State = BcmDisplayRenderWaitLooking;
            usched_cnd_notify_one(&job->Changed);
        }
        return;
    }

    // The job waits. When the step gave its present, or another present now
    // has the earliest deadline, the job must look again. The deadline alone
    // does not tell the presents apart: display-common reports the earliest
    // present of all outputs, and presents that its worker sees first in
    // the same step get the same deadline. A record that was released
    // meanwhile already woke the job and cleared Source.
    if (held && wait.Source == job->Source && wait.Deadline == job->Deadline) {
        return;
    }
    if (job->Source == NULL) {
        return;
    }
    job->State = BcmDisplayRenderWaitLooking;
    __WakeJob(device, job->Source, "waking the job for a new look");
}

bool
BcmDisplayRenderWaitWorks(
    _In_ struct BcmDisplayDevice* device)
{
    return device->RenderWait.State != BcmDisplayRenderWaitFailed &&
           device->RenderWait.State != BcmDisplayRenderWaitStopping;
}

void
BcmDisplayRenderWaitForget(
    _In_ struct BcmDisplayDevice*             device,
    _In_ const struct BcmDisplayRenderSource* source)
{
    struct BcmDisplayRenderWaitJob* job = &device->RenderWait;

    // Source is set only while the job waits, also after a failed wake
    // moved it to Failed.
    if (job->Source != source) {
        return;
    }

    // The record is still mapped here. The job finds Source cleared when the
    // wait ends, and looks again.
    __WakeJob(device, source, "waking the job before the record is released");
    job->Source = NULL;
}

void
BcmDisplayRenderWaitStop(
    _In_ struct BcmDisplayDevice* device)
{
    struct BcmDisplayRenderWaitJob* job = &device->RenderWait;
    struct __WaitName               name;
    oserr_t                         status;

    usched_mtx_lock(device->ModuleLock);
    if (job->Source != NULL) {
        // A failed wake leaves the job in its wait until the deadline of the
        // held present, at most 2 seconds, and the join waits that long.
        status = BcmDisplayRecordWake(job->Source->Record);
        if (status != OS_EOK && status != OS_ENOENT) {
            name = __NameOf(job->Source);
            ERROR(__WAIT_FORMAT "waking the job for the unload failed: %u, the unload waits for the "
                  "present's deadline", __WAIT_ARGS(&name), status);
        }
    }
    job->State = BcmDisplayRenderWaitStopping;
    usched_cnd_notify_all(&job->Changed);
    usched_mtx_unlock(device->ModuleLock);
}
