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
 * SDHCI engine, diagnostics of a failed request: the registers read before
 * the line reset changes them, and the log record with its rate limit. See
 * diagnostics.h.
 */

#define __TRACE
#include <ddk/utils.h>
#include <string.h>

#include "access.h"
#include "adma.h"
#include "controller.h"
#include "diagnostics.h"
#include "registers.h"

static const char*
__DirectionName(
    _In_ enum SDDataDirection direction)
{
    switch (direction) {
        case SDDataRead: return "read";
        case SDDataWrite: return "write";
        case SDDataTuning: return "tuning";
        default: return "no data";
    }
}

// A stop on request and a card removal are no errors of the host, and
// request.c has logged them already.
static bool
__WantsRecord(
    _In_ const SDResult_t* result)
{
    if (result->Status == OS_ECANCELLED && result->TransportErrors == 0) {
        return false;
    }
    return (result->TransportErrors & SD_TRANSPORT_CARD_REMOVED) == 0;
}

// The card sent nothing back: a command timeout and no other error, and the
// line reset proved that the host stopped. See SDHCIDiagnosticsReport.
static bool
__IsPlainNoAnswer(
    _In_ const SDResult_t* result,
    _In_ bool              stopProven)
{
    return stopProven && result->Status == OS_ETIMEOUT &&
           result->TransportErrors == SD_TRANSPORT_COMMAND_TIMEOUT;
}

void
SDHCIDiagnosticsCapture(
    _In_  SDHCIController_t*  controller,
    _Out_ SDHCIDiagnostics_t* diagnostics)
{
    uint32_t index;

    memset(diagnostics, 0, sizeof(*diagnostics));
    diagnostics->AdmaEntry = -1;
    diagnostics->Wanted = __WantsRecord(&controller->Request.Active->Result);
    if (!diagnostics->Wanted) {
        return;
    }

    // Only registers are read here, never the data buffer.
    diagnostics->PresentState = SDHCIRead32(controller, SDHCI_PRESENT_STATE);
    diagnostics->AutoCommandStatus = SDHCIRead16(controller, SDHCI_AUTO_CMD_STATUS);
    diagnostics->AdmaErrorStatus = SDHCIRead8(controller, SDHCI_ADMA_ERROR_STATUS);
    diagnostics->AdmaAddress = SDHCIRead32(controller, SDHCI_ADMA_ADDRESS);
    if (controller->Dma.Format == SDHCIAdmaFormat64) {
        diagnostics->AdmaAddress |= (uint64_t)SDHCIRead32(controller, SDHCI_ADMA_ADDRESS_HIGH) << 32;
    }

    if (SDHCIAdmaTableFindEntry(&controller->Dma.Table, diagnostics->AdmaAddress, &index) == OS_EOK) {
        diagnostics->AdmaEntry = (int)index;
    }

    // Host control 2 shows how far a tuning got: Execute Tuning and
    // Sampling Clock Select, before the abort clears them. Tuning runs only
    // on hosts of version 3.00 or later, which have the register.
    if (controller->Request.Active->Direction == SDDataTuning) {
        diagnostics->HostControl2 = SDHCIRead16(controller, SDHCI_HOST_CONTROL2);
    }
}

static bool
__IsRepeat(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t*          repeatsOut)
{
    SDHCIErrorLog_t*  log = &controller->Request.ErrorLog;
    const SDResult_t* result = &controller->Request.Active->Result;
    uint8_t           opcode = controller->Request.Command.Opcode;

    *repeatsOut = 0;
    if (log->Opcode == opcode && log->Status == result->Status &&
        log->TransportErrors == result->TransportErrors) {
        // The same error again. Log it once per run of
        // SDHCI_ERROR_LOG_REPEAT_LIMIT, with the count.
        log->Repeats++;
        if (log->Repeats < SDHCI_ERROR_LOG_REPEAT_LIMIT) {
            return true;
        }
        *repeatsOut = log->Repeats;
        log->Repeats = 0;
        return false;
    }

    // A different error. Say how often the previous one was left out.
    if (log->Repeats != 0) {
        WARNING("SDHCI %u: the last CMD%u error repeated %u more times",
            controller->Device->Id, log->Opcode, log->Repeats);
    }
    log->Opcode = opcode;
    log->Status = result->Status;
    log->TransportErrors = result->TransportErrors;
    log->Repeats = 0;
    return false;
}

void
SDHCIDiagnosticsReport(
    _In_ SDHCIController_t*        controller,
    _In_ const SDHCIDiagnostics_t* diagnostics,
    _In_ bool                      stopProven)
{
    const SDHCIRequestState_t* state = &controller->Request;
    const SDRequest_t*         request = state->Active;
    uint32_t                   repeats;

    // The end of a tuning can find a card removal after the capture. That
    // request ends as removed, which request.c has logged.
    if (!diagnostics->Wanted || !__WantsRecord(&request->Result)) {
        return;
    }

    // An empty slot without a card detect line is probed with CMD8, CMD55
    // and CMD1 on a schedule, and a card that is Ready gets CMD13 every
    // second. A card that is not there answers none of them, which is no
    // fault of the host. Where the silence is a failure, the card layer says
    // so with its own context (sequence.c, sectors.c, slot.c).
    if (__IsPlainNoAnswer(&request->Result, stopProven)) {
        TRACE("SDHCI %u: no answer to CMD%u (argument 0x%08x)",
            controller->Device->Id, state->Command.Opcode, state->Command.Argument);
        return;
    }
    if (__IsRepeat(controller, &repeats)) {
        return;
    }

    // Two lines, because the system log keeps at most 128 characters of a
    // line. The first says what failed and how, the second what the host
    // registers showed.
    ERROR("SDHCI %u: CMD%u (argument 0x%08x, %s, %u blocks) failed: status %u, transport 0x%04x, "
        "stop status %u, repeated %u times",
        controller->Device->Id, state->Command.Opcode, state->Command.Argument,
        __DirectionName(request->Direction), request->BlockCount, request->Result.Status,
        request->Result.TransportErrors, request->Result.StopStatus, repeats);

    // A tuning request moves no data through the ADMA engine, so its second
    // line shows host control 2 and the tuning blocks that arrived instead.
    if (request->Direction == SDDataTuning) {
        ERROR("SDHCI %u: CMD%u interrupt 0x%08x, present 0x%08x, host control 2 0x%04x, %u tuning blocks",
            controller->Device->Id, state->Command.Opcode, state->Seen, diagnostics->PresentState,
            diagnostics->HostControl2, state->Tuning.BlockCount);
        return;
    }
    ERROR("SDHCI %u: CMD%u interrupt 0x%08x, present 0x%08x, Auto CMD 0x%04x, ADMA state 0x%02x "
        "at 0x%llx (entry %d)",
        controller->Device->Id, state->Command.Opcode, state->Seen, diagnostics->PresentState,
        diagnostics->AutoCommandStatus, diagnostics->AdmaErrorStatus,
        (unsigned long long)diagnostics->AdmaAddress, diagnostics->AdmaEntry);
}
