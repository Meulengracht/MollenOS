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
 * SDHCI engine, command execution. The life of one request:
 *
 *   Submit    Checks the request, builds the ADMA table and accepts it. No
 *             register is written here.
 *   Issue     Waits until the CMD line (and the DAT lines, when the command
 *             uses them) is free. Then clears whatever earlier commands left
 *             in the status (SDHCIInterruptFence), arms the interrupt
 *             signals, programs the registers and writes the command last.
 *   Response  Waits for command complete and reads the response.
 *   Transfer  Waits for transfer complete: the end of the data phase, or of
 *             the card busy after an R1b response.
 *   Stop      With SDStopCmd12, the engine's CMD12 goes through Issue,
 *             Response and Transfer again.
 *   Finish    Fences the interrupt state, fills in the last result fields
 *             and calls Complete.
 *
 * A tuning request (SDDataTuning) is one run of the tuning procedure, whose
 * register steps are in tuning.c:
 *
 *   Submit    Checks the request against the tuning rules of host.h. There
 *             is no ADMA table to build.
 *   Issue     As above. Before the first tuning command the tuning begins
 *             (SDHCITuningBegin). The command register has data present
 *             set, and the transfer mode reads one block without DMA.
 *   TuningBlock
 *             Waits for Buffer Read Ready, at most
 *             SDHCI_TUNING_BLOCK_TIMEOUT_US. The host does not deliver the
 *             response, so there is no Response or Transfer phase. Then
 *             SDHCITuningCheck says what comes next: another round through
 *             Issue, success, or no sampling point.
 *   TuningPause
 *             Only before another CMD19: waits SDHCI_TUNING_PAUSE_US, then
 *             goes to Issue. CMD21 goes to Issue at once.
 *   Finish    After success SDHCITuningEnd restores the interrupt enables.
 *             Without a sampling point SDHCITuningAbort also clears the
 *             tuning bits. Both complete without a line reset: the last
 *             block has arrived, so the lines are free and the card has
 *             finished. Status is OS_EOK or OS_EDEVFAULT.
 * Every phase of a tuning command also ends at TuningDeadlineUs, which
 * DataTimeoutUs sets for the whole tuning. A block that does not arrive, a
 * stop request, a card removal or a register fault go to __Recover, which
 * aborts the tuning first. The steps are those of Linux's
 * sdhci_abort_tuning. The tuning bits are cleared and the interrupt enables
 * restored, then the CMD and DAT lines are reset, and CMD12 follows when an
 * MMC device may still be sending its block. Linux restores the enables
 * after the line reset. Here they come first, so the CMD12 finds them in
 * place.
 *
 * Each phase waits for one event. An error bit, an expired deadline, a card
 * removal or a stop request ends the wait early, and the request goes to
 * __Recover: log the diagnostics, reset the CMD and DAT lines, prove that the
 * DMA engine has stopped, send CMD12 when the card may still be in a data
 * state, then Finish. After a removal no CMD12 is sent, the card is gone.
 * Each transition is a small function named after the event that causes it.
 * They are listed in this order near the top, and defined in the same order
 * under "The life of a request".
 *
 * The status bits come from SDHCIRequestProcess, which the worker calls each
 * step. It takes the bits the interrupt path saved, or reads the status
 * register itself while the request is polled. Bits pile up in Seen for the
 * command that runs, so command complete and transfer complete may arrive
 * together or in either order. Errors are checked before success in every
 * phase, so an error in the same snapshot wins.
 *
 * Logging: each failure is logged once, where it is detected. A failed
 * request gets one diagnostic record from SDHCIDiagnosticsReport, and a second
 * one when the CMD12 that __Recover sends fails too, because that failure
 * runs __Recover again. There is one more exception. When the wait for fast
 * interrupt handlers fails at a deadline, interrupt.c logs what failed, and
 * __ReadStatusDirectly logs a second line that names the command.
 */

#define __TRACE
#include <os/barrier.h>
#include <ddk/time.h>
#include <ddk/utils.h>
#include <string.h>

#include "access.h"
#include "adma.h"
#include "bus.h"
#include "controller.h"
#include "diagnostics.h"
#include "event.h"
#include "interrupt.h"
#include "registers.h"
#include "request.h"
#include "worker.h"

// Largest command index. The index field of the command register has 6 bits.
#define __OPCODE_MAXIMUM 63U

// Maps an error bit of the interrupt status to the result. The table is in
// priority order: the first bit found decides Status, so a timeout wins over
// a CRC error that a missing response can also cause.
typedef struct __ErrorMapping {
    uint32_t Bit;
    uint32_t TransportError;
    oserr_t  Status;
} __ErrorMapping_t;

static const __ErrorMapping_t g_errorMappings[] = {
    { SDHCI_INT_COMMAND_TIMEOUT, SD_TRANSPORT_COMMAND_TIMEOUT, OS_ETIMEOUT },
    { SDHCI_INT_DATA_TIMEOUT,    SD_TRANSPORT_DATA_TIMEOUT,    OS_ETIMEOUT },
    { SDHCI_INT_COMMAND_CRC,     SD_TRANSPORT_COMMAND_CRC,     OS_EDEVFAULT },
    { SDHCI_INT_COMMAND_END_BIT, SD_TRANSPORT_COMMAND_END_BIT, OS_EDEVFAULT },
    { SDHCI_INT_COMMAND_INDEX,   SD_TRANSPORT_COMMAND_INDEX,   OS_EDEVFAULT },
    { SDHCI_INT_DATA_CRC,        SD_TRANSPORT_DATA_CRC,        OS_EDEVFAULT },
    { SDHCI_INT_DATA_END_BIT,    SD_TRANSPORT_DATA_END_BIT,    OS_EDEVFAULT },
    { SDHCI_INT_ADMA,            SD_TRANSPORT_DMA,             OS_EDEVFAULT },
    { SDHCI_INT_CURRENT_LIMIT,   SD_TRANSPORT_CURRENT_LIMIT,   OS_EDEVFAULT }
};

// The transitions of a request, in the order a request meets them. They are
// defined further down in the same order, under "The life of a request".
static void __CheckIssue(_In_ SDHCIController_t* controller);
static void __CheckResponse(_In_ SDHCIController_t* controller);
static void __CheckTransfer(_In_ SDHCIController_t* controller);
static void __CheckTuningBlock(_In_ SDHCIController_t* controller);
static void __CheckTuningPause(_In_ SDHCIController_t* controller);
static void __OnResponse(_In_ SDHCIController_t* controller);
static void __OnTransferComplete(_In_ SDHCIController_t* controller);
static void __OnCommandDone(_In_ SDHCIController_t* controller);
static void __OnTuningBlock(_In_ SDHCIController_t* controller);
static void __OnNextTuningBlock(_In_ SDHCIController_t* controller);
static void __OnTuned(_In_ SDHCIController_t* controller);
static void __OnNoSamplingPoint(_In_ SDHCIController_t* controller);
static void __StartStop(_In_ SDHCIController_t* controller);
static void __Finish(_In_ SDHCIController_t* controller);
static void __OnCommandFailed(_In_ SDHCIController_t* controller, _In_ uint32_t errors);
static void __OnDeadline(_In_ SDHCIController_t* controller);
static void __OnCancel(_In_ SDHCIController_t* controller);
static void __OnRegisterFault(_In_ SDHCIController_t* controller);
static void __OnCardRemoved(_In_ SDHCIController_t* controller);
static void __Recover(_In_ SDHCIController_t* controller);

// ---------------------------------------------------------------------------
// Submit and Stop
// ---------------------------------------------------------------------------

static const char*
__CheckFields(
    _In_ const SDRequest_t* request)
{
    if (request->Complete == NULL) {
        return "no Complete function";
    }
    if (request->Opcode > __OPCODE_MAXIMUM) {
        return "opcode above 63";
    }
    if ((unsigned int)request->ResponseType > SDResponseR7) {
        return "unknown response type";
    }
    if ((unsigned int)request->Direction > SDDataTuning) {
        return "unknown data direction";
    }
    if ((unsigned int)request->StopPolicy > SDStopCmd12) {
        return "unknown stop policy";
    }
    if (request->CommandTimeoutUs == 0) {
        return "zero command timeout";
    }
    return NULL;
}

static const char*
__CheckWithoutData(
    _In_ const SDRequest_t* request)
{
    if (request->BlockSize != 0 || request->BlockCount != 0) {
        return "block size or count without data";
    }
    if (request->Data.Segments != NULL || request->Data.SegmentCount != 0 || request->Data.Length != 0) {
        return "data buffer without a data direction";
    }
    if (request->StopPolicy != SDStopNone) {
        return "stop policy without data";
    }
    if (SDResponseHasBusy(request->ResponseType) && request->DataTimeoutUs == 0) {
        return "zero data timeout for an R1b busy wait";
    }
    return NULL;
}

static const char*
__CheckWithData(
    _In_ const SDHostLimits_t* limits,
    _In_ const SDRequest_t*    request)
{
    bool multipleBlocks = request->BlockCount > 1;

    if (request->DataTimeoutUs == 0) {
        return "zero data timeout";
    }
    if (request->BlockSize == 0 || request->BlockSize > limits->MaximumBlockSize) {
        return "block size outside the host limits";
    }
    if (request->BlockCount == 0 || request->BlockCount > limits->MaximumBlockCount) {
        return "block count outside the host limits";
    }
    if (request->Data.Segments == NULL || request->Data.SegmentCount == 0) {
        return "no data segments";
    }
    if (request->Data.Length != (uint64_t)request->BlockSize * request->BlockCount) {
        return "data length differs from block size times block count";
    }

    // CMD18 and CMD25 move blocks until the card gets CMD12, so a transfer of
    // several blocks needs a stop policy.
    if (multipleBlocks && request->StopPolicy == SDStopNone) {
        return "several blocks without a stop policy";
    }
    if ((limits->Flags & SD_HOST_FLAG_AUTO_CMD12_REQUIRED) != 0 &&
        (multipleBlocks || request->StopPolicy != SDStopNone) && request->StopPolicy != SDStopAutoCmd12) {
        return "this host needs Auto CMD12 for multiple-block transfers";
    }
    return NULL;
}

// The tuning command and block size must fit the kind of device on the
// bus (tuning.h): CMD21 with 64 or 128 bytes for an MMC device, CMD19 with
// 64 bytes for an SD card.
static const char*
__CheckTuningCommand(
    _In_ enum SDBusDevice   device,
    _In_ const SDRequest_t* request)
{
    if (device == SDBusDeviceMmc) {
        if (request->Opcode != SDHCI_TUNING_OPCODE_MMC) {
            return "tuning request for an MMC device without CMD21";
        }
        if (request->BlockSize != SDHCI_TUNING_BLOCK_SIZE_4BIT &&
            request->BlockSize != SDHCI_TUNING_BLOCK_SIZE_8BIT) {
            return "tuning block size of an MMC device other than 64 or 128 bytes";
        }
        return NULL;
    }

    if (request->Opcode != SDHCI_TUNING_OPCODE_SD) {
        return "tuning request for an SD card without CMD19";
    }
    if (request->BlockSize != SDHCI_TUNING_BLOCK_SIZE_4BIT) {
        return "tuning block size of an SD card other than 64 bytes";
    }
    return NULL;
}

static const char*
__CheckTuning(
    _In_ SDHCIController_t* controller,
    _In_ const SDRequest_t* request)
{
    const SDHostLimits_t* limits = &controller->Host.Limits;

    // The rules of a tuning request are written at SDDataTuning in host.h.
    // The host tunes at the timing the bus runs at, so the bus must run at a
    // timing that needs tuning, and SetBus has dropped any earlier result.
    if (limits->TuningTimings == 0) {
        return "tuning request, and this host lists no timing that needs tuning";
    }
    if ((SDBusTimingBit(controller->Bus.Settings.Timing) & limits->TuningTimings) == 0) {
        return "tuning request, and the bus runs at a timing without tuning";
    }
    if (request->ResponseType != SDResponseR1) {
        return "tuning request without an R1 response";
    }
    if (request->BlockCount != 1) {
        return "tuning request with a block count other than 1";
    }
    if (request->BlockSize == 0 || request->BlockSize > limits->MaximumBlockSize) {
        return "tuning block size outside the host limits";
    }
    if (request->Data.Segments != NULL || request->Data.SegmentCount != 0 || request->Data.Length != 0) {
        return "tuning request with a data buffer";
    }
    if (request->StopPolicy != SDStopNone) {
        return "tuning request with a stop policy";
    }
    if (request->DataTimeoutUs == 0) {
        return "zero data timeout for a tuning request";
    }
    return __CheckTuningCommand(controller->Bus.Settings.Device, request);
}

static const char*
__CheckRequest(
    _In_ SDHCIController_t* controller,
    _In_ const SDRequest_t* request)
{
    const char* problem;

    problem = __CheckFields(request);
    if (problem != NULL) {
        return problem;
    }
    if (request->Direction == SDDataNone) {
        return __CheckWithoutData(request);
    }
    if (request->Direction == SDDataTuning) {
        return __CheckTuning(controller, request);
    }
    return __CheckWithData(&controller->Host.Limits, request);
}

static oserr_t
__CheckCardPresent(
    _In_ SDHCIController_t* controller)
{
    uint32_t cardState;
    oserr_t  status;

    // A slot without card detect never refuses for this reason. The card
    // layer then finds out by probing.
    status = SDHCICardDetectGetState(controller, &cardState);
    if (status == OS_ENOTSUPPORTED) {
        return OS_EOK;
    }
    if (status != OS_EOK) {
        return status;
    }
    if ((cardState & SD_SLOT_SWITCH_CARD_PRESENT) == 0) {
        return OS_ENOENT;
    }

    // A card can be back in the slot while the card layer still knows no
    // card, or before it has heard of a removal. The card in the slot may
    // then be a different one, so nothing is sent to it yet.
    if (!SDHCICardDetectAllowsRequests(controller)) {
        return OS_ENOENT;
    }
    return OS_EOK;
}

static oserr_t
__BuildTable(
    _In_ SDHCIController_t* controller,
    _In_ const SDRequest_t* request)
{
    oserr_t status;

    // No request runs, so the table is free. A build error is a request the
    // host cannot run (a bad segment, an address the format cannot hold, or
    // more segments than the table has entries). It is refused, because
    // nothing has been sent and the card layer can unmap at once.
    status = SDHCIAdmaTableBuild(
        &controller->Dma.Table,
        request->Data.Segments,
        request->Data.SegmentCount,
        request->Data.Length,
        request->BlockSize
    );
    if (status != OS_EOK) {
        WARNING("SDHCI %u: CMD%u refused, building the ADMA table from %u segments (%llu bytes) failed: %u",
            controller->Device->Id, request->Opcode, request->Data.SegmentCount,
            (unsigned long long)request->Data.Length, status);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static uint16_t
__EncodeCommand(
    _In_ uint8_t             opcode,
    _In_ enum SDResponseType responseType,
    _In_ bool                hasData)
{
    uint16_t bits = (uint16_t)(((uint32_t)opcode << SDHCI_COMMAND_INDEX_SHIFT) & SDHCI_COMMAND_INDEX_MASK);

    if (SDResponseIsLong(responseType)) {
        bits |= SDHCI_COMMAND_RESPONSE_136;
    } else if (SDResponseHasBusy(responseType)) {
        bits |= SDHCI_COMMAND_RESPONSE_48_BUSY;
    } else if (responseType != SDResponseNone) {
        bits |= SDHCI_COMMAND_RESPONSE_48;
    }
    if (SDResponseHasCrc(responseType)) {
        bits |= SDHCI_COMMAND_CRC_CHECK;
    }
    if (SDResponseHasIndex(responseType)) {
        bits |= SDHCI_COMMAND_INDEX_CHECK;
    }
    if (hasData) {
        bits |= SDHCI_COMMAND_DATA_PRESENT;
    }

    // CMD12 is an abort command, after which the host resets its data state.
    if (opcode == SDHCI_STOP_OPCODE) {
        bits |= SDHCI_COMMAND_TYPE_ABORT;
    }
    return bits;
}

static bool
__MovesData(
    _In_ enum SDDataDirection direction)
{
    // Only reads and writes move data through the ADMA table. A tuning block
    // stays in the host.
    return direction == SDDataRead || direction == SDDataWrite;
}

static uint16_t
__EncodeTransferMode(
    _In_ const SDRequest_t* request)
{
    uint16_t mode = SDHCI_TRANSFER_DMA;

    // One block read into the host's own buffer, without DMA, as Linux's
    // sdhci_send_tuning writes the transfer mode.
    if (request->Direction == SDDataTuning) {
        return SDHCI_TRANSFER_READ;
    }

    if (request->Direction == SDDataRead) {
        mode |= SDHCI_TRANSFER_READ;
    }

    // A transfer that ends with CMD12 is a multiple-block transfer, also when
    // it moves one block.
    if (request->BlockCount > 1 || request->StopPolicy != SDStopNone) {
        mode |= SDHCI_TRANSFER_BLOCK_COUNT | SDHCI_TRANSFER_MULTIPLE_BLOCKS;
    }
    if (request->StopPolicy == SDStopAutoCmd12) {
        mode |= SDHCI_TRANSFER_AUTO_CMD12;
    }
    return mode;
}

static void
__LoadRequestCommand(
    _In_ SDHCICommand_t*    command,
    _In_ const SDRequest_t* request)
{
    command->Opcode = request->Opcode;
    command->Argument = request->Argument;
    command->ResponseType = request->ResponseType;
    command->HasData = __MovesData(request->Direction);
    command->IsStop = false;
    command->IsTuning = request->Direction == SDDataTuning;

    // A tuning command has data present set as well: the card sends its
    // tuning block on the DAT lines. Linux's sdhci_send_command sets the
    // flag for tuning commands the same way.
    command->CommandBits = __EncodeCommand(request->Opcode, request->ResponseType, request->Direction != SDDataNone);
    command->TransferMode = request->Direction != SDDataNone ? __EncodeTransferMode(request) : 0;
}

static void
__LoadStopCommand(
    _In_ SDHCICommand_t* command)
{
    // STOP_TRANSMISSION with argument 0 and an R1b response, see host.h.
    command->Opcode = SDHCI_STOP_OPCODE;
    command->Argument = 0;
    command->ResponseType = SDResponseR1b;
    command->HasData = false;
    command->IsStop = true;
    command->IsTuning = false;
    command->CommandBits = __EncodeCommand(SDHCI_STOP_OPCODE, SDResponseR1b, false);
    command->TransferMode = 0;
}

static void
__LimitToTuningDeadline(
    _In_ SDHCIRequestState_t* state)
{
    // Every wait of a tuning command also ends when the time for the whole
    // tuning (DataTimeoutUs) is used up. The engine's CMD12 after a failed
    // tuning gets its own waits.
    if (state->Command.IsTuning && state->TuningDeadlineUs < state->DeadlineUs) {
        state->DeadlineUs = state->TuningDeadlineUs;
    }
}

static void
__EnterIssue(
    _In_ SDHCIRequestState_t* state,
    _In_ uint64_t             nowUs)
{
    // The wait for free lines counts against the command timeout. The worker
    // looks at once, so most commands are written in the next step. The
    // engine's CMD12 is written in the same step, see __Advance.
    state->Phase = SDHCIPhaseIssue;
    state->Seen = 0;
    state->WaitStartUs = nowUs;
    state->NextCheckUs = nowUs;
    state->DeadlineUs = nowUs + state->Active->CommandTimeoutUs;
    __LimitToTuningDeadline(state);
}

static void
__Accept(
    _In_ SDHCIController_t* controller,
    _In_ SDRequest_t*       request)
{
    SDHCIRequestState_t* state = &controller->Request;
    uint64_t             nowUs;

    memset(&request->Result, 0, sizeof(SDResult_t));
    request->Result.Status = OS_EOK;
    request->Result.StopStatus = OS_EOK;

    nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    state->Active = request;
    state->RequestNumber++;
    state->CancelRequested = false;
    state->TransferDone = false;
    state->Polled = SDHCIInterruptNeedsPolling(controller);
    state->TuningDeadlineUs = nowUs + request->DataTimeoutUs;
    __LoadRequestCommand(&state->Command, request);
    __EnterIssue(state, nowUs);
}

oserr_t
SDHCIRequestSubmit(
    _In_ SDHCIController_t* controller,
    _In_ SDRequest_t*       request)
{
    const char* problem;
    oserr_t     status;

    // A controller that was never prepared has no device to name in a log
    // line. The card layer cannot reach one, because its host is published
    // only by the prepare.
    if (controller == NULL || request == NULL || controller->Device == NULL) {
        return OS_EINVALPARAMS;
    }
    if ((controller->Stages & SDHCI_STAGE_CONFIGURED) == 0 ||
        controller->Interrupt.State == SDHCIInterruptNotSetUp) {
        WARNING("SDHCI %u: CMD%u refused, the controller is not set up", controller->Device->Id,
            request->Opcode);
        return OS_EINVALPARAMS;
    }
    if (controller->Request.Active != NULL) {
        WARNING("SDHCI %u: CMD%u refused, CMD%u is still running", controller->Device->Id,
            request->Opcode, controller->Request.Command.Opcode);
        return OS_EBUSY;
    }
    if (SDHCIEventHostFailed(controller)) {
        WARNING("SDHCI %u: CMD%u refused, the controller has failed", controller->Device->Id, request->Opcode);
        return OS_EDEVFAULT;
    }

    problem = __CheckRequest(controller, request);
    if (problem != NULL) {
        WARNING("SDHCI %u: CMD%u refused: %s", controller->Device->Id, request->Opcode, problem);
        return OS_EINVALPARAMS;
    }
    status = __CheckCardPresent(controller);
    if (status != OS_EOK) {
        return status;
    }
    if (__MovesData(request->Direction)) {
        status = __BuildTable(controller, request);
        if (status != OS_EOK) {
            return status;
        }
    }

    __Accept(controller, request);
    return OS_EOK;
}

oserr_t
SDHCIRequestStop(
    _In_ SDHCIController_t* controller,
    _In_ SDRequest_t*       request)
{
    SDHCIRequestState_t* state;

    if (controller == NULL || request == NULL || controller->Request.Active != request) {
        return OS_ENOENT;
    }
    state = &controller->Request;

    // The worker acts on it in its next step, which is due at once.
    state->CancelRequested = true;
    state->NextCheckUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    return OS_EOK;
}

// ---------------------------------------------------------------------------
// Register programming and results
// ---------------------------------------------------------------------------

static bool
__LinesFree(
    _In_ SDHCIController_t* controller)
{
    const SDHCICommand_t* command = &controller->Request.Command;
    uint32_t              mask = SDHCI_PRESENT_COMMAND_INHIBIT;

    // A command that uses the DAT lines waits for them too. The engine's
    // CMD12 does not: it is what ends the data phase that holds them. A
    // tuning command waits for the CMD line only, as in Linux, where
    // sdhci_send_command adds the DAT lines only for commands with a data
    // buffer or a busy response. The block before it has arrived by then.
    if (!command->IsStop && (command->HasData || SDResponseHasBusy(command->ResponseType))) {
        mask |= SDHCI_PRESENT_DATA_INHIBIT;
    }
    return (SDHCIRead32(controller, SDHCI_PRESENT_STATE) & mask) == 0;
}

static oserr_t
__WriteTableAddress(
    _In_ SDHCIController_t* controller)
{
    uint64_t address = controller->Dma.Table.DeviceAddress;
    oserr_t  status;

    // The high word exists only in the 64-bit format. The low word goes last.
    if (controller->Dma.Format == SDHCIAdmaFormat64) {
        status = SDHCIWrite32(controller, SDHCI_ADMA_ADDRESS_HIGH, (uint32_t)(address >> 32));
        if (status != OS_EOK) {
            return status;
        }
    }
    return SDHCIWrite32(controller, SDHCI_ADMA_ADDRESS, (uint32_t)address);
}

static oserr_t
__WriteDataLineSetup(
    _In_ SDHCIController_t* controller)
{
    const SDHCICommand_t* command = &controller->Request.Command;
    const SDRequest_t*    request = controller->Request.Active;
    uint32_t              blocks;
    oserr_t               status;

    if (command->HasData) {
        // The command write starts the descriptor fetch. The table entries
        // Submit wrote must reach memory the device sees before that.
        dma_wmb();
        status = __WriteTableAddress(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    // The hardware data timeout also covers R1b busy. It is set to its
    // maximum, and the software deadline from the request decides instead.
    if (command->HasData || SDResponseHasBusy(command->ResponseType)) {
        status = SDHCIWrite8(controller, SDHCI_TIMEOUT_CONTROL, SDHCI_TIMEOUT_VALUE_MAXIMUM);
        if (status != OS_EOK) {
            return status;
        }
    }

    // A tuning command needs the block size too. It needs neither the table
    // nor the hardware data timeout. The host raises no timeout while it
    // tunes, and the engine waits SDHCI_TUNING_BLOCK_TIMEOUT_US for each
    // block.
    if (!command->HasData && !command->IsTuning) {
        return OS_EOK;
    }

    // One 32-bit write of block size and count, which BCM2711 needs. The
    // SDMA boundary bits of the block size stay zero. A tuning command reads
    // one block of BlockSize bytes, which Submit has checked.
    blocks = (request->BlockSize & SDHCI_BLOCK_SIZE_MASK) | (request->BlockCount << SDHCI_BLOCK_COUNT_WORD_SHIFT);
    return SDHCIWrite32(controller, SDHCI_BLOCK_SIZE_COUNT, blocks);
}

static oserr_t
__WriteCommand(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;
    uint32_t             word;
    oserr_t              status;

    // Nothing that was latched or saved before this write can belong to the
    // command, whether it is left from the previous request, from the failed
    // command before a recovery CMD12, or from a late handler call. Clear it
    // all, then switch signals on before the command can complete.
    status = SDHCIInterruptFence(controller);
    if (status != OS_EOK) {
        return status;
    }
    if (!state->Polled) {
        status = SDHCIInterruptArm(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __WriteDataLineSetup(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = SDHCIWrite32(controller, SDHCI_ARGUMENT, state->Command.Argument);
    if (status != OS_EOK) {
        return status;
    }

    // Transfer mode and command in one 32-bit write, which BCM2711 needs.
    // The command half is the upper half, so the write that starts the
    // command is also the last one.
    word = state->Command.TransferMode | ((uint32_t)state->Command.CommandBits << SDHCI_COMMAND_WORD_SHIFT);
    return SDHCIWrite32(controller, SDHCI_TRANSFER_MODE_COMMAND, word);
}

static void
__EnterResponse(
    _In_ SDHCIRequestState_t* state,
    _In_ uint64_t             nowUs)
{
    // CommandTimeoutUs counts from the command write (host.h). A polled
    // wait starts again here, with reads every SDHCI_POLL_FAST_INTERVAL_US.
    state->Phase = SDHCIPhaseResponse;
    state->WaitStartUs = nowUs;
    state->DeadlineUs = nowUs + state->Active->CommandTimeoutUs;
}

static void
__EnterTransfer(
    _In_ SDHCIRequestState_t* state,
    _In_ uint64_t             nowUs)
{
    // DataTimeoutUs counts from the response. The engine's CMD12 gets a new
    // DataTimeoutUs for its own busy wait: after an error the first one may
    // already be spent.
    state->Phase = SDHCIPhaseTransfer;
    state->DeadlineUs = nowUs + state->Active->DataTimeoutUs;
}

static void
__EnterTuningBlock(
    _In_ SDHCIRequestState_t* state,
    _In_ uint64_t             nowUs)
{
    // The block wait counts from the command write. A polled wait starts
    // again here, with reads every SDHCI_POLL_FAST_INTERVAL_US.
    state->Phase = SDHCIPhaseTuningBlock;
    state->WaitStartUs = nowUs;
    state->DeadlineUs = nowUs + SDHCI_TUNING_BLOCK_TIMEOUT_US;
    __LimitToTuningDeadline(state);
}

static void
__EnterTuningPause(
    _In_ SDHCIRequestState_t* state,
    _In_ uint64_t             nowUs)
{
    // The pause counts from the block that arrived. Only the time ends it,
    // and the whole tuning may still run out during it.
    state->Phase = SDHCIPhaseTuningPause;
    state->Seen = 0;
    state->WaitStartUs = nowUs;
    state->DeadlineUs = state->TuningDeadlineUs;
}

static void
__ReadLongResponse(
    _In_  SDHCIController_t* controller,
    _Out_ uint32_t           response[4])
{
    uint32_t words[SDHCI_RESPONSE_COUNT];
    uint32_t i;

    for (i = 0; i < SDHCI_RESPONSE_COUNT; i++) {
        words[i] = SDHCIRead32(controller, SDHCI_RESPONSE(i));
    }

    // The host leaves out the CRC7 and end bit (card bits 7:0) and keeps
    // card bits 127:8 in bits 119:0 of the four registers. Shifting the whole
    // value up by 8 bits gives the card's bit numbers, stored with the
    // highest word first as host.h defines.
    response[0] = (words[3] << 8) | (words[2] >> 24);
    response[1] = (words[2] << 8) | (words[1] >> 24);
    response[2] = (words[1] << 8) | (words[0] >> 24);
    response[3] = words[0] << 8;
}

static void
__ReadStopResponse(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    SDRequest_t* request = controller->Request.Active;

    request->Result.StopResponse = SDHCIRead32(controller, offset);
    request->Result.CardErrors |= request->Result.StopResponse & request->CardErrorMask;
}

static void
__ReadResponse(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;
    SDResult_t*          result = &state->Active->Result;
    enum SDResponseType  type = state->Command.ResponseType;

    if (state->Command.IsStop) {
        __ReadStopResponse(controller, SDHCI_RESPONSE(0));
        return;
    }
    if (type == SDResponseNone) {
        return;
    }
    if (SDResponseIsLong(type)) {
        __ReadLongResponse(controller, result->Response);
        return;
    }

    // Response register 0 holds card bits 39:8, the 32 card status bits.
    result->Response[0] = SDHCIRead32(controller, SDHCI_RESPONSE(0));
    if (type == SDResponseR1 || type == SDResponseR1b) {
        result->CardErrors |= result->Response[0] & state->Active->CardErrorMask;
    }
}

static void
__RecordFailure(
    _In_ SDHCIController_t* controller,
    _In_ oserr_t            status,
    _In_ uint32_t           transportErrors)
{
    SDResult_t* result = &controller->Request.Active->Result;

    // The first failure decides Status. Later ones only add detail bits.
    result->TransportErrors |= transportErrors;
    if (result->Status == OS_EOK) {
        result->Status = status;
    }
}

static void
__RecordStopFailure(
    _In_ SDHCIController_t* controller,
    _In_ oserr_t            stopStatus)
{
    SDResult_t* result = &controller->Request.Active->Result;

    // A failed stop also fails a request that had no error of its own, since
    // the card may still be in its data state.
    if (result->StopStatus == OS_EOK) {
        result->StopStatus = stopStatus;
    }
    __RecordFailure(controller, stopStatus, SD_TRANSPORT_STOP);
}

static void
__RecordAutoStopFailure(
    _In_ SDHCIController_t* controller)
{
    uint16_t autoStatus;

    // The Auto CMD status register says how the CMD12 failed. Not executed
    // and the CRC, end bit and index errors are faults, a timeout is a
    // timeout.
    autoStatus = SDHCIRead16(controller, SDHCI_AUTO_CMD_STATUS);
    __RecordStopFailure(controller, (autoStatus & SDHCI_AUTO_CMD_TIMEOUT) != 0 ? OS_ETIMEOUT : OS_EDEVFAULT);
}

static void
__RecordRemoval(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;
    SDResult_t*          result = &state->Active->Result;

    // The removal decides Status, also after an earlier error of the same
    // request, because that error most likely came from the card leaving.
    // A removal during the engine's CMD12 also fails the stop.
    WARNING("SDHCI %u: card removed while CMD%u ran", controller->Device->Id, state->Command.Opcode);
    if (state->Command.IsStop && result->StopStatus == OS_EOK) {
        result->StopStatus = OS_ENOENT;
    }
    result->Status = OS_ENOENT;
    result->TransportErrors |= SD_TRANSPORT_CARD_REMOVED;
}

static void
__RecordRequestErrors(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           errors)
{
    SDHCIRequestState_t* state = &controller->Request;
    uint32_t             transport = 0;
    oserr_t              status = OS_EOK;
    size_t               i;

    for (i = 0; i < sizeof(g_errorMappings) / sizeof(g_errorMappings[0]); i++) {
        if ((errors & g_errorMappings[i].Bit) == 0) {
            continue;
        }
        transport |= g_errorMappings[i].TransportError;
        if (status == OS_EOK) {
            status = g_errorMappings[i].Status;
        }
    }

    // Without data, the data timeout bit can only mean that the card stayed
    // busy after an R1b response.
    if (!state->Command.HasData && (transport & SD_TRANSPORT_DATA_TIMEOUT) != 0) {
        transport = (transport & ~SD_TRANSPORT_DATA_TIMEOUT) | SD_TRANSPORT_BUSY_TIMEOUT;
    }
    if (status != OS_EOK) {
        __RecordFailure(controller, status, transport);
    }
    if ((errors & SDHCI_INT_AUTO_CMD) != 0) {
        __RecordAutoStopFailure(controller);
    }
}

static bool
__CardHoldsBusy(
    _In_ SDHCIController_t* controller)
{
    const SDHCIRequestState_t* state = &controller->Request;

    // Busy is the card holding DAT0 low, after an R1b response or while it
    // programs written blocks.
    if (!SDResponseHasBusy(state->Command.ResponseType) && state->Active->Direction != SDDataWrite) {
        return false;
    }
    return (SDHCIRead32(controller, SDHCI_PRESENT_STATE) & SDHCI_PRESENT_DAT0_LEVEL) == 0;
}

static bool
__CardMayBeSending(
    _In_ const SDHCIRequestState_t* state)
{
    // A data command that reached the card may have left it sending or
    // receiving blocks. Single-block commands (SDStopNone) end by themselves.
    if (state->Command.HasData) {
        return state->Active->StopPolicy != SDStopNone && state->Phase != SDHCIPhaseIssue;
    }

    // A tuning command whose block has not arrived may still have the
    // device sending it. CMD12 ends that on an MMC device after CMD21, as
    // Linux's mmc_send_abort_tuning does. An SD card gets none after CMD19.
    // Linux's comment there says that the eMMC specification allows CMD12
    // to stop a tuning command and the SD specification does not. Between
    // two tuning commands the last block has arrived and the card has
    // finished.
    return state->Command.IsTuning && state->Phase == SDHCIPhaseTuningBlock &&
        state->Command.Opcode == SDHCI_TUNING_OPCODE_MMC;
}

static bool
__NeedsStopAfterFailure(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;

    // No new command goes to a host that has failed, or to a removed card.
    return !state->Command.IsStop && __CardMayBeSending(state) && !SDHCIEventHostFailed(controller) &&
        (state->Active->Result.TransportErrors & SD_TRANSPORT_CARD_REMOVED) == 0;
}

// ---------------------------------------------------------------------------
// The life of a request
// ---------------------------------------------------------------------------

static void
__CheckIssue(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;
    uint64_t             nowUs;
    oserr_t              status;

    if (!__LinesFree(controller)) {
        return;
    }

    // The tuning begins right before its first command, once the CMD line
    // is free. Nothing is written for a tuning request before that.
    if (state->Command.IsTuning && state->Tuning.State == SDHCITuningIdle) {
        status = SDHCITuningBegin(controller);
        if (status != OS_EOK) {
            __OnRegisterFault(controller);
            return;
        }
    }

    status = __WriteCommand(controller);
    if (status != OS_EOK) {
        __OnRegisterFault(controller);
        return;
    }

    nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    if (state->Command.IsTuning) {
        __EnterTuningBlock(state, nowUs);
        return;
    }
    __EnterResponse(state, nowUs);
}

static void
__CheckResponse(
    _In_ SDHCIController_t* controller)
{
    uint32_t seen = controller->Request.Seen;

    if ((seen & SDHCI_INT_HANDLED_ERRORS) != 0) {
        __OnCommandFailed(controller, seen & SDHCI_INT_HANDLED_ERRORS);
        return;
    }
    if ((seen & SDHCI_INT_COMMAND_COMPLETE) != 0) {
        __OnResponse(controller);
    }
}

static void
__CheckTransfer(
    _In_ SDHCIController_t* controller)
{
    uint32_t seen = controller->Request.Seen;

    if ((seen & SDHCI_INT_HANDLED_ERRORS) != 0) {
        __OnCommandFailed(controller, seen & SDHCI_INT_HANDLED_ERRORS);
        return;
    }
    if ((seen & SDHCI_INT_TRANSFER_COMPLETE) != 0) {
        __OnTransferComplete(controller);
    }
}

static void
__CheckTuningBlock(
    _In_ SDHCIController_t* controller)
{
    // Only the tuning bit is enabled while tuning runs, so no error bit can
    // arrive here. A block that does not come ends at the deadline.
    if ((controller->Request.Seen & SDHCI_INT_TUNING_BLOCK) != 0) {
        __OnTuningBlock(controller);
    }
}

static void
__CheckTuningPause(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;
    uint64_t             nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);

    if (nowUs < state->WaitStartUs + SDHCI_TUNING_PAUSE_US) {
        return;
    }
    __EnterIssue(state, nowUs);
}

static void
__OnResponse(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;

    __ReadResponse(controller);

    // Data and R1b busy both end with transfer complete. Any other command
    // is done with its response.
    if (state->Command.HasData || SDResponseHasBusy(state->Command.ResponseType)) {
        __EnterTransfer(state, DDKGetTimeUs(OSTimeSource_MONOTONIC));
        return;
    }
    __OnCommandDone(controller);
}

static void
__OnTransferComplete(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;

    // An Auto CMD12 has run when transfer complete arrives without an Auto
    // CMD error. Its response is kept in response register 3.
    if (!state->Command.IsStop && state->Command.HasData) {
        state->TransferDone = true;
        if (state->Active->StopPolicy == SDStopAutoCmd12) {
            __ReadStopResponse(controller, SDHCI_RESPONSE(SDHCI_RESPONSE_AUTO_CMD));
        }
    }
    __OnCommandDone(controller);
}

static void
__OnCommandDone(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;

    if (state->Command.IsStop) {
        __Finish(controller);
        return;
    }

    // The request's own command finished without an error. Without data
    // the DMA engine never started, with data transfer complete has shown
    // that it ended.
    state->Active->Result.HardwareStopped = true;
    if (state->Active->StopPolicy == SDStopCmd12) {
        __StartStop(controller);
        return;
    }
    __Finish(controller);
}

static void
__OnTuningBlock(
    _In_ SDHCIController_t* controller)
{
    switch (SDHCITuningCheck(controller)) {
        case SDHCITuningNextBlock:
            __OnNextTuningBlock(controller);
            break;
        case SDHCITuningTuned:
            __OnTuned(controller);
            break;
        default:
            __OnNoSamplingPoint(controller);
            break;
    }
}

static void
__OnNextTuningBlock(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;
    uint64_t             nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);

    // The host wants another block. An SD card gets the next CMD19 after
    // SDHCI_TUNING_PAUSE_US, as Linux waits host->tuning_delay between two
    // CMD19 (tuning.h). An MMC device gets the next CMD21 at once.
    if (state->Command.Opcode == SDHCI_TUNING_OPCODE_SD) {
        __EnterTuningPause(state, nowUs);
        return;
    }
    __EnterIssue(state, nowUs);
}

static void
__OnTuned(
    _In_ SDHCIController_t* controller)
{
    SDRequest_t* request = controller->Request.Active;
    oserr_t      status;

    // A failed end has marked the controller failed. The usual recovery
    // still proves the stop.
    status = SDHCITuningEnd(controller);
    if (status != OS_EOK) {
        __OnRegisterFault(controller);
        return;
    }

    // The host latched no card change while it tuned. The end looked at the
    // present state, and a removal it found ends the request as removed.
    if (!SDHCICardDetectAllowsRequests(controller)) {
        __OnCardRemoved(controller);
        return;
    }

    // The last block has arrived, so the lines are free, and no DMA ran.
    request->Result.HardwareStopped = true;
    __Finish(controller);
}

static void
__OnNoSamplingPoint(
    _In_ SDHCIController_t* controller)
{
    SDRequest_t* request = controller->Request.Active;
    oserr_t      status;

    // SDHCITuningCheck has logged it. Clearing the tuning bits returns the
    // host to its fixed sampling point. The last block has arrived and the
    // card has finished, so neither a line reset nor a CMD12 is needed, as
    // in Linux's __sdhci_execute_tuning.
    status = SDHCITuningAbort(controller);
    if (status != OS_EOK) {
        __OnRegisterFault(controller);
        return;
    }
    if (!SDHCICardDetectAllowsRequests(controller)) {
        __OnCardRemoved(controller);
        return;
    }
    __RecordFailure(controller, OS_EDEVFAULT, 0);
    request->Result.HardwareStopped = true;
    __Finish(controller);
}

static void
__StartStop(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;

    __LoadStopCommand(&state->Command);
    __EnterIssue(state, DDKGetTimeUs(OSTimeSource_MONOTONIC));
}

static void
__Finish(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;
    SDRequest_t*         request = state->Active;
    SDResult_t*          result = &request->Result;
    oserr_t              status;

    // Count bytes only where they are proven. A completed read has its data
    // in memory even when only its stop failed. A write counts only when
    // everything succeeded, because a card may not have stored the data
    // before a failed stop, whatever the descriptors say.
    if (result->Status == OS_EOK ||
        (request->Direction == SDDataRead && state->TransferDone)) {
        result->ConfirmedBytes = request->Data.Length;
    }

    // Nothing this request left in the hardware or in the saved bits may be
    // credited to the next one. A failure here is reported after Complete,
    // because events are delivered at the end of the worker step.
    status = SDHCIInterruptFence(controller);
    if (status != OS_EOK) {
        SDHCIEventMarkFailed(controller, "the interrupt fence after a request failed", status);
    }

    // The request belongs to the card layer again once Complete is called,
    // and Complete may submit the next one.
    state->Active = NULL;
    state->Phase = SDHCIPhaseIdle;
    request->Complete(request);
}

static void
__OnCommandFailed(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           errors)
{
    // A failed CMD12 is reported apart from the request's own command. Its
    // response or its busy wait can time out, anything else is a fault.
    if (controller->Request.Command.IsStop) {
        __RecordStopFailure(
            controller,
            (errors & (SDHCI_INT_COMMAND_TIMEOUT | SDHCI_INT_DATA_TIMEOUT)) != 0 ? OS_ETIMEOUT : OS_EDEVFAULT
        );
    } else {
        __RecordRequestErrors(controller, errors);
    }
    __Recover(controller);
}

static void
__OnDeadline(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;
    uint32_t             transport = SD_TRANSPORT_DEADLINE;

    // The engine's CMD12 has its own result field. Its transport bit is
    // always SD_TRANSPORT_STOP, so the busy line is not read for it.
    if (state->Command.IsStop) {
        __RecordStopFailure(controller, OS_ETIMEOUT);
        __Recover(controller);
        return;
    }

    if (state->Phase == SDHCIPhaseTransfer && __CardHoldsBusy(controller)) {
        transport = SD_TRANSPORT_BUSY_TIMEOUT;
    }

    // A tuning block that did not arrive in its own wait is a data timeout.
    // The host raises no timeout bit while it tunes. When the time for the
    // whole tuning ran out first, it stays a software deadline.
    if (state->Phase == SDHCIPhaseTuningBlock && state->DeadlineUs < state->TuningDeadlineUs) {
        transport = SD_TRANSPORT_DATA_TIMEOUT;
    }
    __RecordFailure(controller, OS_ETIMEOUT, transport);
    __Recover(controller);
}

static void
__OnCancel(
    _In_ SDHCIController_t* controller)
{
    TRACE("SDHCI %u: CMD%u stopped by request", controller->Device->Id, controller->Request.Command.Opcode);
    __RecordFailure(controller, OS_ECANCELLED, 0);
    __Recover(controller);
}

static void
__OnRegisterFault(
    _In_ SDHCIController_t* controller)
{
    // The failing call has logged the details. A host that rejects register
    // access is treated like one that reports a fault.
    if (controller->Request.Command.IsStop) {
        __RecordStopFailure(controller, OS_EDEVFAULT);
    } else {
        __RecordFailure(controller, OS_EDEVFAULT, 0);
    }
    __Recover(controller);
}

static void
__OnCardRemoved(
    _In_ SDHCIController_t* controller)
{
    __RecordRemoval(controller);
    __Recover(controller);
}

static void
__AbortTuning(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // A failed abort has marked the controller failed, and the recovery goes
    // on: the line reset still proves the stop, and no CMD12 follows.
    status = SDHCITuningAbort(controller);
    if (status != OS_EOK) {
        return;
    }

    // The host latched no card change while it tuned. The abort looked at
    // the present state. A removal it found decides the result, and keeps
    // the CMD12 from going to an empty slot.
    if (!SDHCICardDetectAllowsRequests(controller) &&
        (controller->Request.Active->Result.TransportErrors & SD_TRANSPORT_CARD_REMOVED) == 0) {
        __RecordRemoval(controller);
    }
}

static void
__Recover(
    _In_ SDHCIController_t* controller)
{
    SDResult_t*        result = &controller->Request.Active->Result;
    SDHCIDiagnostics_t diagnostics;
    oserr_t            status;

    // Diagnostics first, while the registers still show the failure.
    SDHCIDiagnosticsCapture(controller, &diagnostics);

    // A tuning that still runs ends before the line reset, so the tuning
    // bits are clear and the interrupt enables are normal again for the
    // CMD12 below. Linux's sdhci_abort_tuning clears the tuning bits first
    // too.
    if (controller->Request.Tuning.State == SDHCITuningRunning) {
        __AbortTuning(controller);
    }

    // Only a finished line reset with no transfer left proves that the DMA
    // engine no longer touches the buffer. Without that proof the buffer must
    // stay allocated, and the host takes no work until a full reset. The
    // record is logged once the proof is known, because a card that did not
    // answer with the host proven stopped is only traced.
    status = SDHCIBusResetLines(controller);
    SDHCIDiagnosticsReport(controller, &diagnostics, status == OS_EOK);
    if (status != OS_EOK) {
        SDHCIEventMarkFailed(controller, "the line reset did not prove the DMA stop", status);
        __Finish(controller);
        return;
    }
    result->HardwareStopped = true;

    if (__NeedsStopAfterFailure(controller)) {
        __StartStop(controller);
        return;
    }
    __Finish(controller);
}

// ---------------------------------------------------------------------------
// The worker step
// ---------------------------------------------------------------------------

static void
__CheckPhase(
    _In_ SDHCIController_t* controller)
{
    switch (controller->Request.Phase) {
        case SDHCIPhaseIssue:
            __CheckIssue(controller);
            break;
        case SDHCIPhaseResponse:
            __CheckResponse(controller);
            break;
        case SDHCIPhaseTransfer:
            __CheckTransfer(controller);
            break;
        case SDHCIPhaseTuningBlock:
            __CheckTuningBlock(controller);
            break;
        case SDHCIPhaseTuningPause:
            __CheckTuningPause(controller);
            break;
        default:
            break;
    }
}

static bool
__IsSameRequest(
    _In_ const SDHCIRequestState_t* state,
    _In_ uint32_t                   requestNumber)
{
    // The card layer's step runner submits the same SDRequest_t again from
    // its Complete function, with the next command in it. The pointer then
    // stays the same, so only the number tells the two requests apart.
    return state->Active != NULL && state->RequestNumber == requestNumber;
}

static void
__Advance(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           requestNumber)
{
    SDHCIRequestState_t*   state = &controller->Request;
    enum SDHCIRequestPhase phase;

    // One snapshot can end several phases, for example command complete and
    // transfer complete together. Keep going while the phase of the same
    // request moves on. The engine's CMD12 belongs to its request, so it is
    // written in this step. Stop once the request has completed, also when
    // Complete has already accepted the next one, the same SDRequest_t
    // object included. That one gets its own step, which takes the card
    // detect bits and the time first, as worker.h describes.
    do {
        phase = state->Phase;
        __CheckPhase(controller);
    } while (__IsSameRequest(state, requestNumber) && state->Phase != phase);
}

static oserr_t
__TakeStatus(
    _In_  SDHCIController_t* controller,
    _Out_ uint32_t*          bitsOut)
{
    SDHCIRequestState_t* state = &controller->Request;
    uint32_t             polled;
    oserr_t              status;

    *bitsOut = SDHCIInterruptTake(controller);
    if (!state->Polled || state->Phase == SDHCIPhaseIssue) {
        return OS_EOK;
    }
    status = SDHCIInterruptReadStatus(controller, &polled);
    *bitsOut |= polled;
    return status;
}

static void
__AddStatus(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           bits)
{
    SDHCIRequestState_t* state = &controller->Request;

    if (bits == 0) {
        return;
    }

    // Before the command write nothing can belong to it. The fence of the
    // previous request should have left nothing, so this is worth a warning.
    if (state->Phase == SDHCIPhaseIssue) {
        WARNING("SDHCI %u: status 0x%08x arrived before CMD%u was written, ignored",
            controller->Device->Id, bits, state->Command.Opcode);
        return;
    }
    state->Seen |= bits;
}

static void
__ReadStatusDirectly(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           requestNumber)
{
    SDHCIRequestState_t*   state = &controller->Request;
    enum SDHCIRequestPhase phase = state->Phase;
    uint8_t                opcode = state->Active->Opcode;
    uint32_t               registerBits;
    uint32_t               handlerBits = 0;
    uint32_t               lostBits;
    oserr_t                status;

    // The opcode is copied above for the log lines. __Advance below can
    // complete the request, and the card layer may then fill it again for
    // its next command.
    //
    // Before a deadline counts, look in both places the status can be. The
    // order matters:
    // 1. Read the register. This finds bits whose interrupt was lost.
    // 2. Wait until no fast handler runs. A handler acknowledges its bits in
    //    the register before it saves them in Pending, so for a moment they
    //    are in neither place. It counts itself in Running before it reads
    //    the register, so a handler that acknowledged bits before step 1 is
    //    either still counted, and this wait covers it, or has saved them.
    // 3. Take what the handlers saved, after the wait, so nothing they save
    //    during the wait is missed.
    // When the wait fails, the deadline counts with what the register gave.
    status = SDHCIInterruptReadStatus(controller, &registerBits);
    if (status != OS_EOK) {
        __OnRegisterFault(controller);
        return;
    }
    status = SDHCIInterruptWaitForHandlers(controller);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: waiting for the fast interrupt handler at the deadline of CMD%u failed: %u",
            controller->Device->Id, opcode, status);
    } else {
        handlerBits = SDHCIInterruptTake(controller);
    }

    __AddStatus(controller, registerBits | handlerBits);
    __Advance(controller, requestNumber);
    if (__IsSameRequest(state, requestNumber) && state->Phase == phase) {
        return;
    }

    // The request moved on. Say where the status came from, so the log
    // tells a lost interrupt from one that came late. A handler can read a
    // bit in the same moment as the read above. That bit had its interrupt,
    // so it counts as late and not as lost.
    lostBits = registerBits & ~handlerBits;
    if (lostBits != 0) {
        WARNING("SDHCI %u: no interrupt for status 0x%08x of CMD%u, found it by reading the register",
            controller->Device->Id, lostBits, opcode);
    }
    if (handlerBits != 0) {
        WARNING("SDHCI %u: late interrupt for status 0x%08x of CMD%u, its handler saved it as the deadline passed",
            controller->Device->Id, handlerBits, opcode);
    }
}

static uint64_t
__PollIntervalUs(
    _In_ const SDHCIRequestState_t* state,
    _In_ uint64_t                   nowUs)
{
    // The start of a wait is read often, see SDHCI_POLL_FAST_PERIOD_US in
    // request.h.
    if (nowUs < state->WaitStartUs + SDHCI_POLL_FAST_PERIOD_US) {
        return SDHCI_POLL_FAST_INTERVAL_US;
    }
    return SDHCI_POLL_SLOW_INTERVAL_US;
}

static bool
__WaitIsPolled(
    _In_ const SDHCIRequestState_t* state)
{
    // Free lines raise no interrupt, so the Issue phase is always polled.
    // The tuning pause waits for the time alone and reads nothing.
    if (state->Phase == SDHCIPhaseTuningPause) {
        return false;
    }
    return state->Polled || state->Phase == SDHCIPhaseIssue;
}

static void
__PlanNextCheck(
    _In_ SDHCIRequestState_t* state,
    _In_ uint64_t             nowUs)
{
    // The worker wakes when the tuning pause has passed.
    if (state->Phase == SDHCIPhaseTuningPause) {
        state->NextCheckUs = state->WaitStartUs + SDHCI_TUNING_PAUSE_US;
        return;
    }
    if (!__WaitIsPolled(state)) {
        // The interrupt path wakes the worker. The deadline still applies.
        state->NextCheckUs = SDHCI_WAKE_NEVER;
        return;
    }
    state->NextCheckUs = nowUs + __PollIntervalUs(state, nowUs);
}

void
SDHCIRequestProcess(
    _In_ SDHCIController_t* controller)
{
    SDHCIRequestState_t* state = &controller->Request;
    uint32_t             requestNumber = state->RequestNumber;
    uint64_t             nowUs;
    uint32_t             bits;
    oserr_t              status;

    if (state->Active == NULL) {
        return;
    }

    // The time is taken before the status, so a status read after the
    // deadline is still looked at before the deadline counts.
    nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    status = __TakeStatus(controller, &bits);
    __AddStatus(controller, bits);
    if (status != OS_EOK) {
        __OnRegisterFault(controller);
        return;
    }

    // SDHCICardDetectProcess has run earlier in this step, and a debounce
    // in the step before may have seen the removal. Card detect then allows
    // no requests: the card cannot finish this one, or it may be another
    // card. A removal wins over anything else in the same snapshot.
    if (!SDHCICardDetectAllowsRequests(controller)) {
        __OnCardRemoved(controller);
        return;
    }
    __Advance(controller, requestNumber);
    if (!__IsSameRequest(state, requestNumber)) {
        return;
    }

    // A stop request ends the request's own command. Once only the engine's
    // CMD12 is left, the request is already stopping.
    if (state->CancelRequested && !state->Command.IsStop) {
        __OnCancel(controller);
        return;
    }

    // With interrupts, the status can still be on its way at the deadline.
    // __ReadStatusDirectly looks for it before the deadline counts.
    if (nowUs >= state->DeadlineUs && !__WaitIsPolled(state)) {
        __ReadStatusDirectly(controller, requestNumber);
        if (!__IsSameRequest(state, requestNumber)) {
            return;
        }
    }
    if (nowUs >= state->DeadlineUs) {
        __OnDeadline(controller);
        return;
    }

    // A command write above may have started a new wait after nowUs.
    __PlanNextCheck(state, DDKGetTimeUs(OSTimeSource_MONOTONIC));
}

void
SDHCIRequestNextWake(
    _In_  SDHCIController_t* controller,
    _Out_ SDHCIWake_t*       wakeOut)
{
    const SDHCIRequestState_t* state = &controller->Request;
    uint64_t                   nowUs;

    wakeOut->AtUs = SDHCI_WAKE_NEVER;
    wakeOut->Stall = false;
    if (state->Active == NULL) {
        return;
    }

    nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    wakeOut->AtUs = state->NextCheckUs < state->DeadlineUs ? state->NextCheckUs : state->DeadlineUs;
    wakeOut->Stall = __WaitIsPolled(state) && __PollIntervalUs(state, nowUs) == SDHCI_POLL_FAST_INTERVAL_US;
}
