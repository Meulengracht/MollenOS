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
 * Regular work on a controller: link polling and teardown retries. See
 * process.h.
 */

#include <ddk/time.h>
#include <ddk/utils.h>

#include "rp1-gem.h"

/**
 * Work out how long to wait after the given number of failed teardown
 * attempts in a row. The first failure waits
 * RP1_GEM_TEARDOWN_RETRY_INTERVAL_MS, and each further one doubles the wait
 * up to RP1_GEM_TEARDOWN_RETRY_MAX_INTERVAL_MS.
 */
static uint32_t
__TeardownRetryWait(
    _In_ uint32_t failures)
{
    uint32_t waitMs = RP1_GEM_TEARDOWN_RETRY_INTERVAL_MS;

    for (uint32_t i = 1; i < failures && waitMs < RP1_GEM_TEARDOWN_RETRY_MAX_INTERVAL_MS; i++) {
        waitMs *= 2;
    }
    return waitMs < RP1_GEM_TEARDOWN_RETRY_MAX_INTERVAL_MS ? waitMs : RP1_GEM_TEARDOWN_RETRY_MAX_INTERVAL_MS;
}

oserr_t
Rp1GemControllerShutdown(
    _InOut_ Rp1GemController_t* controller)
{
    Rp1GemTeardownRetry_t* retry = &controller->Teardown;
    uint32_t               waitMs;
    oserr_t                status;

    status = Rp1GemControllerDestroy(controller);
    if (status == OS_EOK) {
        if (retry->Failures != 0) {
            WARNING("RP1 GEM: teardown finished after %u failed attempts", retry->Failures);
        }
        retry->Failures = 0;
        return OS_EOK;
    }

    // The steps inside the teardown log what went wrong. Only the first
    // failure is an error here. Later ones repeat it, so they are warnings.
    if (retry->Failures < UINT32_MAX) {
        retry->Failures++;
    }
    waitMs = __TeardownRetryWait(retry->Failures);
    if (retry->Failures == 1) {
        ERROR("RP1 GEM: teardown failed (%u), trying again in %u ms", status, waitMs);
    } else {
        WARNING("RP1 GEM: teardown attempt %u failed (%u), trying again in %u ms",
            retry->Failures, status, waitMs);
    }
    retry->NextAttempt = DDKGetTimeMs(OSTimeSource_MONOTONIC) + waitMs;
    return status;
}

static uint32_t
__ProcessTeardown(
    _InOut_ Rp1GemController_t* controller,
    _In_    uint64_t            now)
{
    oserr_t status;

    if (now >= controller->Teardown.NextAttempt) {
        // Rp1GemControllerShutdown logs the failure and moves NextAttempt forward.
        status = Rp1GemControllerShutdown(controller);
        if (status == OS_EOK) {
            return RP1_GEM_POLL_INTERVAL_MS;
        }
    }

    if (controller->Teardown.NextAttempt <= now) {
        return RP1_GEM_POLL_INTERVAL_MS;
    }
    return (uint32_t)(controller->Teardown.NextAttempt - now);
}

uint32_t
Rp1GemControllerProcessInterval(
    _In_ const Rp1GemController_t* controller)
{
    return controller->Interrupt.State == RP1_GEM_INTERRUPT_ENABLED ?
        RP1_GEM_MAINTENANCE_INTERVAL_MS : RP1_GEM_POLL_INTERVAL_MS;
}

void
Rp1GemControllerProcessQueues(
    _InOut_ Rp1GemController_t* controller)
{
    uint32_t causes;
    oserr_t  status;

    // Take the recorded causes before emptying the rings. A cause the handler
    // records after this point is kept for the next pass, so a frame that
    // arrives while we work always has an interrupt waiting for it.
    causes = Rp1GemInterruptTakeCauses(controller);

    // Teardown can leave the GEM running after a failed stop. A late event
    // must not resume ring work or switch causes on while cleanup retries.
    if (controller->State != RP1_GEM_STATE_READY) {
        return;
    }

    // A DMA bus error means the GEM may have read or written the wrong
    // memory. The rings cannot be trusted, so the client has to stop and
    // start the adapter, which sets the GEM up again.
    if (causes & RP1_GEM_INT_HRESP) {
        ERROR("RP1 GEM %u: the GEM reported a DMA bus error (HRESP)", controller->Device->Id);
        EthernetFault(&controller->Adapter, OS_EDEVFAULT);
    }
    EthernetPoll(&controller->Adapter);

    // Switch the causes on only after the rings are empty, so the GEM does
    // not interrupt for every frame while we are still working. While the
    // queues wait or are stopped the causes stay off, and resume switches
    // them on.
    if (causes == 0) {
        return;
    }
    status = Rp1GemInterruptUnmask(controller, causes & RP1_GEM_INTERRUPT_SERVICE_CAUSES);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: enabling causes 0x%x again failed: %u", controller->Device->Id, causes, status);
        EthernetFault(&controller->Adapter, status);
    }
}

void
Rp1GemControllerProcessInterrupt(
    _InOut_ Rp1GemController_t* controller)
{
    // Reset the event before taking the causes. If the handler runs after
    // this point, it signals again, so its causes always get a wake-up.
    Rp1GemInterruptResetEvent(controller);
    Rp1GemControllerProcessQueues(controller);
}

uint32_t
Rp1GemControllerProcess(
    _InOut_ Rp1GemController_t* controller)
{
    uint64_t now;

    now = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    if (controller->State != RP1_GEM_STATE_READY) {
        return __ProcessTeardown(controller, now);
    }

    // EthernetReadConfiguration faults the session and logs when the read
    // fails, so its status needs no handling here.
    if (now >= controller->Link.NextPoll) {
        (void)EthernetReadConfiguration(&controller->Adapter);
        controller->Link.NextPoll = now + Rp1GemLinkPollInterval(controller);
    }
    Rp1GemLogProgress(controller);
    Rp1GemControllerProcessQueues(controller);
    return Rp1GemControllerProcessInterval(controller);
}
