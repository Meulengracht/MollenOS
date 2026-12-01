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
 * SDHCI engine, the register steps of sampling clock tuning. See tuning.h
 * for the procedure and for how request.c uses these steps.
 *
 * Logging: register write failures are logged by the access functions. A
 * failed end of tuning marks the controller failed, which logs once more
 * with the cause. A tuning that found no sampling point is logged here.
 */

#define __TRACE
#include <ddk/utils.h>

#include "access.h"
#include "controller.h"
#include "event.h"
#include "interrupt.h"
#include "registers.h"
#include "tuning.h"

oserr_t
SDHCITuningBegin(
    _In_ SDHCIController_t* controller)
{
    SDHCITuning_t* tuning = &controller->Request.Tuning;
    uint16_t       value;
    oserr_t        status;

    // The state changes first, so an abort also undoes a begin that fails
    // half way.
    tuning->State = SDHCITuningRunning;
    tuning->BlockCount = 0;

    // Execute Tuning starts the procedure. The 1.8 V enable bit and the bus
    // speed mode stay as SetBus wrote them, as in Linux's
    // sdhci_start_tuning. Sampling Clock Select is clear, because the SetBus
    // that set the timing dropped any earlier result.
    value = SDHCIRead16(controller, SDHCI_HOST_CONTROL2);
    status = SDHCIWrite16(controller, SDHCI_HOST_CONTROL2, value | SDHCI_HOST_CONTROL2_EXEC_TUNING);
    if (status != OS_EOK) {
        return status;
    }
    return SDHCIInterruptLimitToTuning(controller);
}

enum SDHCITuningProgress
SDHCITuningCheck(
    _In_ SDHCIController_t* controller)
{
    SDHCITuning_t* tuning = &controller->Request.Tuning;
    uint16_t       value;

    // The host clears Execute Tuning when it has finished, and sets
    // Sampling Clock Select when it found a point that works. This is the
    // check of Linux's __sdhci_execute_tuning after each block.
    tuning->BlockCount++;
    value = SDHCIRead16(controller, SDHCI_HOST_CONTROL2);
    if ((value & SDHCI_HOST_CONTROL2_EXEC_TUNING) == 0) {
        if ((value & SDHCI_HOST_CONTROL2_TUNED_CLOCK) != 0) {
            TRACE("SDHCI %u: tuned after %u tuning blocks", controller->Device->Id, tuning->BlockCount);
            return SDHCITuningTuned;
        }
        WARNING("SDHCI %u: tuning found no sampling point after %u tuning blocks (host control 2 0x%04x)",
            controller->Device->Id, tuning->BlockCount, value);
        return SDHCITuningNoSamplingPoint;
    }

    if (tuning->BlockCount >= SDHCI_TUNING_COMMAND_LIMIT) {
        WARNING("SDHCI %u: tuning did not end within %u tuning blocks (host control 2 0x%04x)",
            controller->Device->Id, SDHCI_TUNING_COMMAND_LIMIT, value);
        return SDHCITuningNoSamplingPoint;
    }
    return SDHCITuningNextBlock;
}

static oserr_t
__RestoreInterrupts(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // Without its normal enables the host latches neither request status
    // nor card changes. Only a full reset restores them now.
    status = SDHCIInterruptEndTuning(controller);
    if (status != OS_EOK) {
        SDHCIEventMarkFailed(controller, "restoring the interrupt enables after tuning failed", status);
        return status;
    }

    // Card detect changes were not latched while the enables were limited.
    SDHCICardDetectRecheck(controller);
    return OS_EOK;
}

oserr_t
SDHCITuningEnd(
    _In_ SDHCIController_t* controller)
{
    controller->Request.Tuning.State = SDHCITuningIdle;
    return __RestoreInterrupts(controller);
}

oserr_t
SDHCITuningAbort(
    _In_ SDHCIController_t* controller)
{
    SDHCITuning_t* tuning = &controller->Request.Tuning;
    uint16_t       value;
    oserr_t        status;

    if (tuning->State == SDHCITuningIdle) {
        return OS_EOK;
    }
    tuning->State = SDHCITuningIdle;

    // Clearing both bits stops a tuning that still runs and returns the host
    // to its fixed sampling point, as Linux's sdhci_reset_tuning does. A host
    // that kept either bit would sample at an unknown point, so only a full
    // reset, which clears host control 2, makes it usable again.
    value = SDHCIRead16(controller, SDHCI_HOST_CONTROL2);
    value &= (uint16_t)~(SDHCI_HOST_CONTROL2_EXEC_TUNING | SDHCI_HOST_CONTROL2_TUNED_CLOCK);
    status = SDHCIWrite16(controller, SDHCI_HOST_CONTROL2, value);
    if (status != OS_EOK) {
        SDHCIEventMarkFailed(controller, "clearing the tuning bits failed", status);
        return status;
    }
    return __RestoreInterrupts(controller);
}
