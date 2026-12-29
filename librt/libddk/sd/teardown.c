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
 * SD slot teardown. See teardown.h for the rules, the threading and the
 * locking.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <os/usched/usched.h>
#include <time.h>

#include <ddk/sd/teardown.h>

// Room on top of the slot's own stop budget. A pending delay is removed at
// once, and a command in flight is stopped by a line reset, which takes
// milliseconds. The rest covers the worker waking late between the slot's
// steps. It brings the wait to 45 seconds.
#define __TEARDOWN_MARGIN_US       7000000U

// Longest wait for the slot to stop, in microseconds: the slot's stop budget
// (filed's answers and the adapter's cleanup, see SD_SLOT_STOP_BUDGET_US) and
// the margin above.
#define __TEARDOWN_STOP_TIMEOUT_US (SD_SLOT_STOP_BUDGET_US + __TEARDOWN_MARGIN_US)

void
SDSlotTeardownInitialize(
    _In_ SDSlotTeardown_t* teardown,
    _In_ uuid_t            logId)
{
    teardown->LogId = logId;
    usched_mtx_init(&teardown->Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&teardown->Changed);
    teardown->State = SDSlotTeardownNotStarted;
    teardown->SlotStatus = OS_EOK;
}

void
SDSlotTeardownOnStopped(
    _In_ SDSlotTeardown_t* teardown,
    _In_ oserr_t           status)
{
    usched_mtx_lock(&teardown->Lock);
    teardown->State = SDSlotTeardownStopped;
    teardown->SlotStatus = status;
    usched_cnd_notify_all(&teardown->Changed);
    usched_mtx_unlock(&teardown->Lock);
}

bool
SDSlotTeardownIsKept(
    _In_ SDSlotTeardown_t* teardown)
{
    enum SDSlotTeardownState state;

    usched_mtx_lock(&teardown->Lock);
    state = teardown->State;
    usched_mtx_unlock(&teardown->Lock);
    return state == SDSlotTeardownKept;
}

// Waits on Changed until the Stopped callback has run, at most
// __TEARDOWN_STOP_TIMEOUT_US. Returns OS_ETIMEOUT when it has not, and
// OS_EUNKNOWN (logged here) when the clock for the wait cannot be read.
static oserr_t
__WaitForStopped(
    _In_ SDSlotTeardown_t* teardown)
{
    struct timespec until;
    oserr_t         status = OS_EOK;

    if (usched_deadline_after_us(__TEARDOWN_STOP_TIMEOUT_US, &until) != 0) {
        ERROR("SD slot %u: reading the monotonic clock for the worker wait failed: errno %i", teardown->LogId, errno);
        return OS_EUNKNOWN;
    }

    usched_mtx_lock(&teardown->Lock);
    while (teardown->State != SDSlotTeardownStopped) {
        if (usched_cnd_timedwait(&teardown->Changed, &teardown->Lock, &until) != 0) {
            // Check once more, the state may have changed with the timeout.
            if (teardown->State != SDSlotTeardownStopped) {
                status = OS_ETIMEOUT;
            }
            break;
        }
    }
    usched_mtx_unlock(&teardown->Lock);
    return status;
}

// The first teardown of a slot: asks the slot to stop and waits for its
// Stopped callback. A wait that ends without the callback (a timeout, or a
// clock error that __WaitForStopped has logged) moves the teardown to
// SDSlotTeardownLate and is logged here, once. State must be
// SDSlotTeardownStopping.
static oserr_t
__StopFirstTime(
    _In_ SDSlotTeardown_t* teardown,
    _In_ SDSlot_t*         slot)
{
    oserr_t status;
    bool    late = false;

    status = SDSlotStop(slot);
    if (status != OS_EOK) {
        ERROR("SD slot %u: scheduling the slot stop failed: %u", teardown->LogId, status);
        // No stop was scheduled, so no Stopped callback can come. The next
        // attempt calls SDSlotStop again.
        usched_mtx_lock(&teardown->Lock);
        teardown->State = SDSlotTeardownNotStarted;
        usched_mtx_unlock(&teardown->Lock);
        return status;
    }

    status = __WaitForStopped(teardown);
    if (status == OS_EOK) {
        return OS_EOK;
    }

    // The callback may have arrived just after the wait ended. Then the
    // state is SDSlotTeardownStopped already and must stay so.
    usched_mtx_lock(&teardown->Lock);
    if (teardown->State == SDSlotTeardownStopping) {
        teardown->State = SDSlotTeardownLate;
        late = true;
    }
    usched_mtx_unlock(&teardown->Lock);
    if (!late) {
        return OS_EOK;
    }
    ERROR("SD slot %u: the slot did not report stopped within %u ms: %u, later passes check without waiting",
        teardown->LogId, __TEARDOWN_STOP_TIMEOUT_US / 1000U, status);
    return status;
}

oserr_t
SDSlotTeardownStop(
    _In_    SDSlotTeardown_t* teardown,
    _InOut_ SDSlot_t**        slot)
{
    enum SDSlotTeardownState state;
    oserr_t                  status;

    if (*slot == NULL) {
        return OS_EOK;
    }

    usched_mtx_lock(&teardown->Lock);
    state = teardown->State;
    if (state == SDSlotTeardownNotStarted) {
        teardown->State = SDSlotTeardownStopping;
    }
    usched_mtx_unlock(&teardown->Lock);

    if (state == SDSlotTeardownNotStarted) {
        status = __StopFirstTime(teardown, *slot);
        if (status != OS_EOK) {
            return status;
        }
    }

    usched_mtx_lock(&teardown->Lock);
    state = teardown->State;
    status = teardown->SlotStatus;
    usched_mtx_unlock(&teardown->Lock);
    switch (state) {
        case SDSlotTeardownLate:
            // Still no Stopped callback. Logged by the first attempt.
            return OS_ETIMEOUT;
        case SDSlotTeardownKept:
            // Logged when the callback was first seen.
            return status;
        case SDSlotTeardownStopped:
            break;
        default:
            ERROR("SD slot %u: slot teardown in unexpected state %u", teardown->LogId, (unsigned int)state);
            return OS_EUNKNOWN;
    }

    if (status != OS_EOK) {
        ERROR("SD slot %u: the slot keeps DMA memory the host may still use, keeping the device for good: %u",
            teardown->LogId, status);
        usched_mtx_lock(&teardown->Lock);
        teardown->State = SDSlotTeardownKept;
        usched_mtx_unlock(&teardown->Lock);
        return status;
    }

    status = SDSlotDestroy(*slot);
    if (status != OS_EOK) {
        ERROR("SD slot %u: destroying the slot failed: %u", teardown->LogId, status);
        return status;
    }
    *slot = NULL;
    return OS_EOK;
}
