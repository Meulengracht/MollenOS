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
 * SDHCI engine, command execution and recovery. request.c runs one
 * SDRequest_t at a time through the phases below, and decides how to recover
 * after a failed command. The line reset that proves the stop is in bus.c
 * (SDHCIBusResetLines), the record of the failure in diagnostics.c, and the
 * register steps of a tuning request in tuning.c. See the overview at the
 * top of request.c for the life of one request.
 */

#ifndef __SDHCI_REQUEST_H__
#define __SDHCI_REQUEST_H__

#include <os/osdefs.h>
#include <ddk/sd/host.h>
#include "diagnostics.h"
#include "tuning.h"
#include "types.h"
#include "worker.h"

// STOP_TRANSMISSION. The engine sends it to end a multiple-block transfer.
#define SDHCI_STOP_OPCODE            12U

// Polled waits. For the first SDHCI_POLL_FAST_PERIOD_US of a wait the worker
// reads the status every SDHCI_POLL_FAST_INTERVAL_US with a busy wait, after
// that every SDHCI_POLL_SLOW_INTERVAL_US with a sleep. A command at 400 kHz
// takes 250 to 600 microseconds, so it ends in the fast part.
#define SDHCI_POLL_FAST_INTERVAL_US  50U
#define SDHCI_POLL_FAST_PERIOD_US    2000U
#define SDHCI_POLL_SLOW_INTERVAL_US  1000U

/**
 * What the accepted request waits for. Every phase ends in one of three
 * ways: the event it waits for, an error, or its deadline. A stop request
 * (SDHostOperations_t.Stop) also ends the waiting phases of the request's
 * own command.
 */
enum SDHCIRequestPhase {
    // No request is accepted.
    SDHCIPhaseIdle,
    // Accepted. Waiting for the CMD line, and the DAT lines when the command
    // uses them, to be free. Ends with the command write.
    SDHCIPhaseIssue,
    // Command written. Waiting for command complete, which carries the
    // response.
    SDHCIPhaseResponse,
    // Response read. Waiting for transfer complete, which ends the data
    // phase or the card busy after an R1b response.
    SDHCIPhaseTransfer,
    // Tuning command written. Waiting for Buffer Read Ready
    // (SDHCI_INT_TUNING_BLOCK), which says the host has received the tuning
    // block. A tuning command has no Response or Transfer phase: the host
    // signals neither while it tunes.
    SDHCIPhaseTuningBlock,
    // A CMD19 tuning block arrived and the host wants another one. Waiting
    // SDHCI_TUNING_PAUSE_US from the block (WaitStartUs) before the next
    // CMD19 goes to Issue. No event ends this wait, only the time. The
    // deadline of the whole tuning still applies.
    SDHCIPhaseTuningPause
};

/**
 * @brief The command the engine runs right now: the request's own command,
 * or the CMD12 the engine sends to end its data phase.
 */
typedef struct SDHCICommand {
    uint8_t             Opcode;
    uint32_t            Argument;
    enum SDResponseType ResponseType;
    // Encoded values for SDHCI_COMMAND and SDHCI_TRANSFER_MODE.
    uint16_t            CommandBits;
    uint16_t            TransferMode;
    // The command moves data through the ADMA table.
    bool                HasData;
    // The command is the engine's CMD12.
    bool                IsStop;
    // The command is a tuning command (SDDataTuning). Its block goes to the
    // host's own buffer, where the host checks it, so HasData is false.
    bool                IsTuning;
} SDHCICommand_t;

/**
 * @brief Request state of one controller. Worker only.
 *
 * Active is NULL and Phase is SDHCIPhaseIdle while no request is accepted.
 * Everything from Command to Tuning describes the accepted request and is
 * set again when the next one is accepted.
 */
typedef struct SDHCIRequestState {
    SDRequest_t*           Active;
    // Raised by one each time a request is accepted. It tells two accepted
    // requests apart when the card layer submits the same SDRequest_t again
    // from its Complete function, so Active alone cannot.
    uint32_t               RequestNumber;
    enum SDHCIRequestPhase Phase;
    SDHCICommand_t         Command;
    // SDHCI_INT_* bits seen for Command so far.
    uint32_t               Seen;
    // Monotonic times in microseconds: when the current wait started (the
    // acceptance or a command write), when the worker should look again,
    // and when the current phase times out.
    uint64_t               WaitStartUs;
    uint64_t               NextCheckUs;
    uint64_t               DeadlineUs;
    // The request completes by polling, see SDHCIInterruptNeedsPolling.
    bool                   Polled;
    // SDHostOperations_t.Stop was called for the request.
    bool                   CancelRequested;
    // Transfer complete was seen for the request's own data command.
    bool                   TransferDone;
    // For a tuning request: when the whole tuning must have ended,
    // DataTimeoutUs after the request was accepted.
    uint64_t               TuningDeadlineUs;
    // For a tuning request: the run of the tuning procedure (tuning.h).
    SDHCITuning_t          Tuning;
    // Kept across requests, see SDHCIDiagnosticsReport (diagnostics.h).
    SDHCIErrorLog_t        ErrorLog;
} SDHCIRequestState_t;

/**
 * @brief Implements SDHostOperations_t.Submit. See host.h for the contract.
 *
 * Every check runs before any register is touched, so a refused request
 * changes nothing. The checks, in order: NULL arguments or a controller that
 * was never prepared (OS_EINVALPARAMS, not logged, as there is no device to
 * name), an unconfigured controller or one without its interrupt
 * (OS_EINVALPARAMS), another accepted request (OS_EBUSY), a failed
 * controller (OS_EDEVFAULT), the request fields against host.h and
 * SDHostLimits_t (OS_EINVALPARAMS), with the rules of SDDataTuning for a
 * tuning request (the bus must run at a timing that needs tuning), card
 * presence when the slot has card
 * detect (OS_ENOENT when the present state shows no card, when the card
 * layer knows no card, or while a removal waits to be reported, see
 * event.h), and the ADMA table build for a data command (OS_EINVALPARAMS).
 * Each refusal except the first and the card presence is logged as a
 * WARNING. An accepted request writes no register either: the worker's next
 * step writes the command.
 */
__EXTERN oserr_t
SDHCIRequestSubmit(
    _In_ SDHCIController_t* controller,
    _In_ SDRequest_t*       request);

/**
 * @brief Implements SDHostOperations_t.Stop. See host.h for the contract.
 *
 * Only marks the request. The worker's next step ends a tuning that runs,
 * resets the lines, proves the stop and completes it with OS_ECANCELLED. Once the request's own
 * command has finished and only the engine's CMD12 is left, the request is
 * already stopping and its result stays as it is.
 */
__EXTERN oserr_t
SDHCIRequestStop(
    _In_ SDHCIController_t* controller,
    _In_ SDRequest_t*       request);

/**
 * @brief Advance the accepted request with what the host reports now.
 * Called by SDHCIWorkerRunOnce, after SDHCICardDetectProcess. May call the
 * request's Complete function. When card detect allows no requests (a
 * removal waits to be reported, or the card layer knows no card), the
 * request ends with OS_ENOENT and SD_TRANSPORT_CARD_REMOVED, after the line
 * reset and the stop proof, and without a CMD12. The same happens when the
 * end of a tuning finds that the card was removed while it ran.
 * @param controller Controller to process.
 */
__EXTERN void
SDHCIRequestProcess(
    _In_ SDHCIController_t* controller);

/**
 * @brief Report when the accepted request needs the worker again.
 * @param controller Controller to check.
 * @param wakeOut Receives the time and whether to busy-wait for it.
 *                SDHCI_WAKE_NEVER when no request is accepted.
 */
__EXTERN void
SDHCIRequestNextWake(
    _In_  SDHCIController_t* controller,
    _Out_ SDHCIWake_t*       wakeOut);

#endif //!__SDHCI_REQUEST_H__
