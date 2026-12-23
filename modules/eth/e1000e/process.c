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
 * Regular work on a controller: the link, the rings, wake-ups from the interrupt
 * and teardown retries.
 * See process.h.
 */

#include <ddk/time.h>
#include <ddk/utils.h>

#include "e1000e.h"

/**
 * Work out how long to wait after the given number of failed teardown
 * attempts in a row. The first failure waits
 * E1000E_TEARDOWN_RETRY_INTERVAL_MS, and each further one doubles the wait
 * up to E1000E_TEARDOWN_RETRY_MAX_INTERVAL_MS.
 */
static uint32_t
__TeardownRetryWait(
    _In_ uint32_t failures)
{
    uint32_t waitMs = E1000E_TEARDOWN_RETRY_INTERVAL_MS;

    for (uint32_t i = 1; i < failures && waitMs < E1000E_TEARDOWN_RETRY_MAX_INTERVAL_MS; i++) {
        waitMs *= 2;
    }
    return waitMs < E1000E_TEARDOWN_RETRY_MAX_INTERVAL_MS ? waitMs : E1000E_TEARDOWN_RETRY_MAX_INTERVAL_MS;
}

oserr_t
E1000eControllerShutdown(
    _InOut_ E1000eController_t* controller)
{
    E1000eTeardownRetry_t* retry = &controller->Teardown;
    uuid_t                 deviceId = controller->Device->Base.Id;
    uint32_t               waitMs;
    oserr_t                status;

    status = E1000eControllerDestroy(controller);
    if (status == OS_EOK) {
        if (retry->Failures != 0) {
            WARNING("e1000e %u: teardown finished after %u failed attempts", deviceId, retry->Failures);
        }
        retry->Failures = 0;
        return OS_EOK;
    }

    // The card is gone and its memory is kept, which was logged. Another
    // attempt would change nothing.
    if (controller->State == E1000E_STATE_ABANDONED) {
        return status;
    }

    // The steps inside the teardown log what went wrong. Only the first
    // failure is an error here. Later ones repeat it, so they are warnings.
    if (retry->Failures < UINT32_MAX) {
        retry->Failures++;
    }
    waitMs = __TeardownRetryWait(retry->Failures);
    if (retry->Failures == 1) {
        ERROR("e1000e %u: teardown failed (%u), trying again in %u ms", deviceId, status, waitMs);
    } else {
        WARNING("e1000e %u: teardown attempt %u failed (%u), trying again in %u ms",
            deviceId, retry->Failures, status, waitMs);
    }
    retry->NextAttempt = DDKGetTimeMs(OSTimeSource_MONOTONIC) + waitMs;
    return status;
}

/**
 * Handle everything that happened on a ready controller since the last call.
 */
static void
__ServiceController(
    _InOut_ E1000eController_t* controller,
    _In_    uint64_t            now)
{
    uint32_t causes;
    oserr_t  status;

    // The causes are taken before the rings are emptied. A frame that arrives
    // later has a cause of its own, which stays for the next call.
    causes = E1000eInterruptTakeCauses(controller);

    // The link goes first, as the stall check of the rings depends on it. A
    // failed read is logged and faults the session, so its status needs no
    // handling here. The causes of a card that is gone read as all ones, which
    // includes LSC, so the link read finds that out at once.
    if ((causes & E1000E_ICR_LSC) || now >= controller->Link.NextPoll) {
        (void)EthernetReadConfiguration(&controller->Adapter);
        controller->Link.NextPoll = now + E1000eLinkPollInterval(controller);
    }

    // A cause of the family can mean that the card must be reset. The rings are
    // then left as they are, and the causes stay off until the reset. The step
    // logs what it found. A card that is gone reads as if every cause happened.
    if (controller->Link.State != E1000E_LINK_LOST) {
        status = controller->Family->CheckCauses(controller, causes);
        if (status != OS_EOK) {
            EthernetFault(&controller->Adapter, status);
            return;
        }
    }

    // The card does not say how many frames it lost, so each call reports at
    // most one of a kind. A receive error only counts on a link that is up.
    if (controller->Link.State != E1000E_LINK_LOST && (causes & E1000E_ICR_RXO)) {
        EthernetReportReceiveDrop(&controller->Adapter, EthernetReceiveNoBuffer);
    }
    if (E1000eLinkIsUp(controller) && (causes & E1000E_ICR_RXSEQ)) {
        EthernetReportReceiveDrop(&controller->Adapter, EthernetReceiveError);
    }
    EthernetPoll(&controller->Adapter);

    // The fast handler switched the causes off. They go on again only now, so
    // the card does not interrupt for every frame while the rings are emptied.
    if (!(causes & E1000E_ICR_INT_ASSERTED)) {
        return;
    }
    E1000eLogInterrupt(controller, causes);

    // The write logs its own failure. Without the causes only the slow pass
    // finds frames, so the client has to start the adapter again.
    status = E1000eInterruptEnableCauses(controller);
    if (status != OS_EOK) {
        EthernetFault(&controller->Adapter, status);
    }
}

uint32_t
E1000eControllerProcess(
    _InOut_ E1000eController_t* controller)
{
    uint64_t now;

    now = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    if (controller->State != E1000E_STATE_READY) {
        // The shutdown logs a failure and moves NextAttempt forward, so its
        // status needs no handling here.
        if (now >= controller->Teardown.NextAttempt) {
            (void)E1000eControllerShutdown(controller);
        }
        return E1000E_IDLE_INTERVAL_MS;
    }

    __ServiceController(controller, now);
    E1000eLogSummary(controller);
    return controller->Interrupt.State == E1000E_INTERRUPT_ENABLED ?
        E1000E_MAINTENANCE_INTERVAL_MS : E1000E_POLL_INTERVAL_MS;
}

void
E1000eControllerProcessInterrupt(
    _InOut_ E1000eController_t* controller)
{
    // The event is reset before the causes are taken. A handler that runs after
    // this signals again, so its causes always get a wake-up.
    E1000eInterruptResetEvent(controller);
    if (controller->State == E1000E_STATE_READY) {
        __ServiceController(controller, DDKGetTimeMs(OSTimeSource_MONOTONIC));
    }
}
