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
 * Parts of card setup that SD setup (sd_setup.c) and MMC setup (mmc_setup.c)
 * share. See setup.h.
 *
 * CMD0, CMD2, CMD7, CMD9, CMD13 and CMD16 have the same numbers, arguments
 * and answers on SD and MMC, so the shared steps use the SD names of
 * sd_commands.h for them. Where SD and MMC differ, the code reads
 * SDCard_t.Kind.
 */

#include <os/barrier.h>
#include <ddk/dma/dma.h>
#include <os/syslog.h>
#include "setup.h"
#include <string.h>

// Longest wait for the card's busy signal after an R1b command such as CMD7.
// The card can still be finishing an earlier write, which may take up to
// 500 ms on an SDXC card (4.6.2.2 of the SD Physical Layer Simplified
// Specification), the longest write time that specification allows. MMC
// setup uses the same value.
#define __BUSY_TIMEOUT_US 500000U

// Wait between operating conditions attempts (ACMD41 on SD, CMD1 on MMC)
// while the card powers up, and the sum of those waits before setup gives
// up. See SDSetupRetryOperatingCondition. A card takes up to 1 s to power up,
// and most cards are ready within tens of milliseconds, so 10 ms finds a
// ready card soon while it keeps the attempts to at most 100.
#define __OCR_RETRY_DELAY_US 10000U
#define __OCR_BUDGET_US      1000000U

// Printable ASCII, from the space character up to the tilde. Everything
// else in a CID text field is shown as '?' in the log.
#define __PRINTABLE_FIRST 0x20U
#define __PRINTABLE_LAST  0x7EU

// Sectors in one MiB, for the capacity in the "ready" line.
#define __SECTORS_PER_MIB ((1024U * 1024U) / SD_SECTOR_SIZE)

// Words of the log and the sequence name that differ between SD and MMC. The
// start of every log line comes from SDCardLogName.
typedef struct __KindNames {
    // What the log calls the card: "card" or "device".
    const char* Card;
    // Name of the setup sequence, which the runner logs with a failed step.
    const char* Sequence;
} __KindNames_t;

static const __KindNames_t g_kindNames[] = {
    [SDCardKindSd]  = { "card",   "SD setup" },
    [SDCardKindMmc] = { "device", "MMC setup" },
};

// The words of the card's kind. Kind is set by SDSetupBegin before any step
// runs.
static const __KindNames_t*
__Names(
    _In_ const SDCard_t* card)
{
    return &g_kindNames[card->Kind];
}

/////////////////////////////////////////////////////////////////////////////
// Bus settings.

oserr_t
SDSetupSetBus(
    _In_ SDCard_t*        card,
    _In_ uint32_t         clockHz,
    _In_ enum SDBusWidth  width,
    _In_ enum SDBusTiming timing,
    _In_ enum SDBusPower  power)
{
    SDBusSettings_t settings = {
        .ClockHz = clockHz,
        .Width = width,
        .Timing = timing,
        .Power = power,
        .Device = card->Kind == SDCardKindMmc ? SDBusDeviceMmc : SDBusDeviceSd,
        .Signal = card->Signal
    };
    uint32_t        selectedClockHz = 0;
    oserr_t         oserr;

    // Every SetBus call drops the tuning result, also one that fails
    // (host.h).
    card->Tuning = SDCardTuningNone;
    oserr = card->Host->Operations->SetBus(card->Host, &settings, &selectedClockHz);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A running clock was requested, so zero breaks the host contract. Every
    // later step derives its waits from the clock, and sector I/O refuses a
    // card without one.
    if (clockHz != 0 && selectedClockHz == 0) {
        WARNING("%s: the host reported a stopped clock for a request of %u Hz", SDCardLogName(card), clockHz);
        return OS_EDEVFAULT;
    }

    card->ClockHz = selectedClockHz;
    card->Width = width;
    card->Timing = timing;
    return OS_EOK;
}

uint32_t
SDSetupClockLimit(
    _In_ const SDCard_t* card)
{
    const SDHostLimits_t* limits = &card->Host->Limits;
    uint32_t              clockHz = SD_CARD_SETUP_CLOCK_HZ;

    if (limits->MaximumClockHz < clockHz) {
        clockHz = limits->MaximumClockHz;
    }
    if (clockHz == 0 || clockHz < limits->MinimumClockHz) {
        return 0;
    }
    return clockHz;
}

oserr_t
SDSetupApplySetupBus(
    _In_ SDCard_t* card)
{
    uint32_t clockLimit;

    clockLimit = SDSetupClockLimit(card);
    if (clockLimit == 0) {
        return OS_ENOTSUPPORTED;
    }
    return SDSetupSetBus(card, clockLimit, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
}

uint32_t
SDSetupDataClockLimit(
    _In_ const SDCard_t* card,
    _In_ uint32_t        timingClockHz)
{
    uint32_t clockLimit = timingClockHz;
    uint32_t optionLimit = card->Setup.Options.DataClockLimitHz;

    if (optionLimit != 0 && optionLimit < clockLimit) {
        clockLimit = optionLimit < SD_CARD_SETUP_CLOCK_HZ ? SD_CARD_SETUP_CLOCK_HZ : optionLimit;
    }
    if (card->Host->Limits.MaximumClockHz < clockLimit) {
        clockLimit = card->Host->Limits.MaximumClockHz;
    }
    return clockLimit;
}

SDStart_t
SDSetupDataClockStart(
    _In_ SDCard_t* card,
    _In_ uint32_t  timingClockHz)
{
    oserr_t oserr;

    oserr = SDSetupSetBus(card, SDSetupDataClockLimit(card, timingClockHz), card->Width, card->Timing, SDBusPowerOn);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    return SDStartNoCommand();
}

/////////////////////////////////////////////////////////////////////////////
// Timings.

bool
SDSetupTimingAllowed(
    _In_ const SDCard_t*  card,
    _In_ enum SDBusTiming timing)
{
    uint32_t timingBit = SDBusTimingBit(timing);

    if (timing == SDBusTimingDefault) {
        return true;
    }
    return (card->Host->Limits.Timings & timingBit) != 0 &&
           (card->Setup.Options.BlockedTimings & timingBit) == 0;
}

bool
SDSetupTuningNeeded(
    _In_ const SDCard_t* card)
{
    return (card->Host->Limits.TuningTimings & SDBusTimingBit(card->Timing)) != 0;
}

void
SDSetupBeginTimingPart(
    _In_ SDCard_t*        card,
    _In_ enum SDBusTiming timing)
{
    card->Setup.Part = SDCardSetupPartTiming;
    card->Setup.SwitchTiming = timing;
}

/////////////////////////////////////////////////////////////////////////////
// Requests.

void
SDSetupPrepareCommand(
    _In_ SDCard_t*           card,
    _In_ SDRequest_t*        request,
    _In_ uint8_t             opcode,
    _In_ uint32_t            argument,
    _In_ enum SDResponseType responseType)
{
    request->Opcode = opcode;
    request->Argument = argument;
    request->ResponseType = responseType;
    request->CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;
    if (responseType == SDResponseR1 || responseType == SDResponseR1b) {
        request->CardErrorMask = SDCardR1ErrorMask(card);
    }
    if (SDResponseHasBusy(responseType)) {
        request->DataTimeoutUs = __BUSY_TIMEOUT_US;
    }
}

SDStart_t
SDSetupStartControlRead(
    _In_ SDCard_t*    card,
    _In_ SDRequest_t* request,
    _In_ uint8_t      opcode,
    _In_ uint32_t     argument,
    _In_ uint32_t     size,
    _In_ uint32_t     timeoutUs)
{
    const struct DMASegment* segments;
    uint32_t                 segmentCount = 0;

    // The host contract promises a control buffer of at least 512 bytes in
    // one aligned segment, so each refusal below is a host error.
    if (card->Host->ControlBuffer == NULL) {
        ERROR("%s: CMD%u needs the host's control buffer, and the host has none", SDCardLogName(card), opcode);
        return SDStartFail(OS_ENOTSUPPORTED);
    }
    segments = DMABufferSegments(card->Host->ControlBuffer, &segmentCount);
    if (segments == NULL || segmentCount == 0) {
        ERROR("%s: the host's control buffer has no segment for CMD%u", SDCardLogName(card), opcode);
        return SDStartFail(OS_EINVALPARAMS);
    }
    if (segments[0].Length < size) {
        ERROR("%s: the host's control buffer holds %llu bytes in its first segment, CMD%u needs %u",
              SDCardLogName(card), (unsigned long long)segments[0].Length, opcode, size);
        return SDStartFail(OS_EINVALPARAMS);
    }
    if ((segments[0].Address % SD_DATA_ALIGNMENT) != 0) {
        ERROR("%s: the host's control buffer at 0x%llx is not %u-byte aligned for CMD%u",
              SDCardLogName(card), (unsigned long long)segments[0].Address, SD_DATA_ALIGNMENT, opcode);
        return SDStartFail(OS_EINVALPARAMS);
    }

    // The request points at the segment until it completes, so the segment
    // lives in the card and not on the stack.
    card->Setup.ControlSegment.Address = segments[0].Address;
    card->Setup.ControlSegment.Length = size;
    SDSetupPrepareCommand(card, request, opcode, argument, SDResponseR1);
    request->Direction = SDDataRead;
    request->StopPolicy = SDStopNone;
    request->BlockSize = size;
    request->BlockCount = 1;
    request->DataTimeoutUs = timeoutUs;
    request->Data.Segments = &card->Setup.ControlSegment;
    request->Data.SegmentCount = 1;
    request->Data.Length = size;
    return SDStartSubmit();
}

const uint8_t*
SDSetupControlData(
    _In_ const SDCard_t* card)
{
    // The controller wrote the bytes. Order the CPU's reads after it.
    dma_rmb();
    return DMABufferData(card->Host->ControlBuffer);
}

SDVerdict_t
SDSetupRetryOperatingCondition(
    _In_ SDCard_t*    card,
    _In_ unsigned int retryStep)
{
    if (card->Setup.OperatingConditionWaitedUs >= __OCR_BUDGET_US) {
        return SDVerdictFail(OS_ETIMEOUT);
    }
    card->Setup.OperatingConditionWaitedUs += __OCR_RETRY_DELAY_US;
    return SDVerdictGoTo(retryStep, __OCR_RETRY_DELAY_US);
}

/////////////////////////////////////////////////////////////////////////////
// Shared steps. setup.h describes each one.

SDStart_t
SDSetupGoIdleStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDSetupPrepareCommand(context, request, SD_CMD_GO_IDLE_STATE, 0, SDResponseNone);
    return SDStartSubmit();
}

SDVerdict_t
SDSetupGoIdleFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    (void)context;
    if (result->Status != OS_EOK) {
        return SDVerdictFail(result->Status);
    }
    return SDVerdictNext();
}

SDStart_t
SDSetupIdentifyStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDSetupPrepareCommand(context, request, SD_CMD_ALL_SEND_CID, 0, SDResponseR2);
    return SDStartSubmit();
}

SDVerdict_t
SDSetupIdentifyFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    if (result->Status != OS_EOK) {
        return SDVerdictFail(result->Status);
    }
    if (card->Kind == SDCardKindMmc) {
        oserr = MMCCidDecode(result->Response, &card->MMCRegisters.Cid);
    } else {
        oserr = SDCidDecode(result->Response, &card->SDRegisters.Cid);
    }
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }
    return SDVerdictNext();
}

SDStart_t
SDSetupCardDataStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    SDSetupPrepareCommand(
        card,
        request,
        SD_CMD_SEND_CSD,
        SDRelativeAddressArgument(card->RelativeAddress),
        SDResponseR2
    );
    return SDStartSubmit();
}

SDStart_t
SDSetupSelectStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    SDSetupPrepareCommand(
        card,
        request,
        SD_CMD_SELECT_CARD,
        SDRelativeAddressArgument(card->RelativeAddress),
        SDResponseR1b
    );
    return SDStartSubmit();
}

SDStart_t
SDSetupBlockLengthStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (card->Addressing == SDCardAddressingSectors) {
        return SDStartSkip();
    }
    SDSetupPrepareCommand(card, request, SD_CMD_SET_BLOCKLEN, SD_SECTOR_SIZE, SDResponseR1);
    return SDStartSubmit();
}

SDVerdict_t
SDSetupAcceptedFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    oserr_t oserr;

    (void)context;
    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }
    return SDVerdictNext();
}

SDStart_t
SDSetupStatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCardPrepareStatus(context, request);
    return SDStartSubmit();
}

SDVerdict_t
SDSetupStatusFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    oserr_t oserr;

    (void)context;
    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }
    if (!SDCardReadyForData(result->Response[0])) {
        return SDVerdictFail(OS_EPROTOCOL);
    }
    return SDVerdictNext();
}

SDStart_t
SDSetupWriteProtectStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    SDHost_t* host = card->Host;
    uint32_t  state = 0;
    oserr_t   oserr;

    (void)request;
    if (card->Kind == SDCardKindMmc) {
        card->WriteProtected = card->MMCRegisters.Csd.PermanentWriteProtect ||
                               card->MMCRegisters.Csd.TemporaryWriteProtect;
    } else {
        card->WriteProtected = card->SDRegisters.Csd.PermanentWriteProtect ||
                               card->SDRegisters.Csd.TemporaryWriteProtect;
    }
    if ((host->Limits.Flags & SD_HOST_FLAG_WRITE_PROTECT) == 0) {
        return SDStartNoCommand();
    }

    oserr = host->Operations->GetCardState(host, &state);
    if (oserr == OS_ENOTSUPPORTED) {
        // A slot without working card detect, such as a broken-cd board,
        // cannot read its switch either. The CSD bits decide.
        TRACE("%s: the host cannot read the write protect switch, the CSD decides", SDCardLogName(card));
        return SDStartNoCommand();
    }
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    if ((state & SD_SLOT_SWITCH_CARD_PRESENT) == 0) {
        return SDStartFail(OS_ENOENT);
    }
    if ((state & SD_SLOT_SWITCH_WRITE_PROTECTED) != 0) {
        card->WriteProtected = true;
    }
    return SDStartNoCommand();
}

/////////////////////////////////////////////////////////////////////////////
// Start and end of a setup.

// Copies a CID text field for the log, with every byte that is not plain
// printable ASCII replaced by '?'.
static void
__PrintableText(
    _In_  const char* text,
    _Out_ char*       printable,
    _In_  size_t      size)
{
    size_t i;

    for (i = 0; i + 1U < size && text[i] != '\0'; i++) {
        unsigned char character = (unsigned char)text[i];
        printable[i] = (character >= __PRINTABLE_FIRST && character <= __PRINTABLE_LAST) ? (char)character : '?';
    }
    printable[i] = '\0';
}

// The product buffer of __LogReady is sized for the longer MMC name.
_Static_assert(sizeof(((SDCard_t*)0)->MMCRegisters.Cid.ProductName) >= sizeof(((SDCard_t*)0)->SDRegisters.Cid.ProductName),
               "the product buffer must hold the SD product name too");

// One NOTICE line for a ready card: "SD: card ready, ..." or "MMC: device
// ready, ...". The QEMU runners look for these lines. The kernel log cuts a
// message at OSKERNELLOG_MESSAGE_MAX (255) characters. With the longest
// texts of every field (a 20-digit size in MiB, "HS400 with enhanced
// strobe" and a 10-digit clock) this line stays below 160, so it is never
// cut.
static void
__LogReady(
    _In_ const SDCard_t* card)
{
    char        product[sizeof(card->MMCRegisters.Cid.ProductName)];
    const char* productName = card->SDRegisters.Cid.ProductName;
    uint8_t     manufacturerId = card->SDRegisters.Cid.ManufacturerId;

    if (card->Kind == SDCardKindMmc) {
        productName = card->MMCRegisters.Cid.ProductName;
        manufacturerId = card->MMCRegisters.Cid.ManufacturerId;
    }
    __PrintableText(productName, product, sizeof(product));
    NOTICE("%s: %s ready, manufacturer 0x%02x, product \"%s\", %llu MiB, %s addressing, %s, %s, %u Hz",
           SDCardLogName(card),
           __Names(card)->Card,
           manufacturerId,
           product,
           (unsigned long long)(card->SectorCount / __SECTORS_PER_MIB),
           card->Addressing == SDCardAddressingSectors ? "sector" : "byte",
           SDCardDataLinesText(card->Width),
           SDCardTimingText(card->Timing),
           card->ClockHz);
}

// Result of a setup whose card command or check failed. A failure in the
// part that switched the lines to 1.8 V, to more data lines or to a faster
// timing names that feature, so the caller can leave it out the next time.
static enum SDCardSetupResult
__CommandFailureResult(
    _In_ const SDCard_t* card)
{
    switch (card->Setup.Part) {
        case SDCardSetupPartSignal:
            return SDCardSetupSignalFailed;
        case SDCardSetupPartBusWidth:
            return SDCardSetupBusWidthFailed;
        case SDCardSetupPartTiming:
            return SDCardSetupTimingFailed;
        default:
            return SDCardSetupFailed;
    }
}

// Done callback of both setup sequences. The runner has already logged a
// failed step. A request without stop proof is checked first, because the
// host needs a reset whatever the step or its status was. OS_ENOENT comes
// from a "no card" answer (no SD-only command answered on SD, no answer to
// the first CMD1 on MMC), from a host that knows the slot is empty, or from a
// card removed during setup. All of them mean the slot holds no card of this
// kind that can be used. A step that failed before its command reached the
// card is a host failure. No SetBus error is the card's doing (see SetBus in
// host.h), and a removed card shows up as OS_ENOENT, which is checked before
// it. A cancelled setup did not fail in a command, so it stays
// SDCardSetupFailed.
static void
__SetupDone(
    _In_ void*   context,
    _In_ oserr_t status)
{
    SDCard_t*              card = context;
    SDCardSetupDoneFn      done = card->Setup.Done;
    void*                  doneContext = card->Setup.DoneContext;
    enum SDCardSetupResult result;

    if (card->Setup.Sequence.Failure == SDSequenceFailureNoStopProof) {
        card->State = SDCardStateFailed;
        result = SDCardSetupNoStopProof;
    } else if (status == OS_EOK) {
        card->State = SDCardStateReady;
        result = SDCardSetupReady;
        if (!card->Setup.Options.Quiet) {
            __LogReady(card);
        }
    } else if (status == OS_ENOENT) {
        card->State = SDCardStateNoCard;
        result = SDCardSetupNoCard;
    } else if (card->Setup.Sequence.Failure == SDSequenceFailureHost) {
        card->State = SDCardStateFailed;
        result = SDCardSetupHostFailed;
    } else if (card->Setup.Sequence.Failure == SDSequenceFailureCommand) {
        card->State = SDCardStateFailed;
        result = __CommandFailureResult(card);
    } else {
        card->State = SDCardStateFailed;
        result = SDCardSetupFailed;
    }
    done(card, result, status, doneContext);
}

oserr_t
SDSetupBegin(
    _In_ SDCard_t*                   card,
    _In_ SDHost_t*                   host,
    _In_ const SDCardSetupOptions_t* options,
    _In_ SDCardSetupDoneFn           done,
    _In_ void*                       context,
    _In_ enum SDCardKind             kind,
    _In_ const SDStep_t*             steps,
    _In_ unsigned int                stepCount)
{
    uint32_t generation;
    oserr_t  oserr;

    if (card == NULL || host == NULL || host->Operations == NULL || options == NULL || done == NULL) {
        return OS_EINVALPARAMS;
    }
    if (card->State == SDCardStateSettingUp) {
        return OS_EBUSY;
    }

    // Nothing from an earlier card, or from the SD attempt before an MMC
    // setup, may carry over to this one.
    generation = card->MediaGeneration + 1U;
    memset(card, 0, sizeof(*card));
    card->Host = host;
    card->Kind = kind;
    card->MediaGeneration = generation;
    card->State = SDCardStateSettingUp;
    card->Setup.Done = done;
    card->Setup.DoneContext = context;
    card->Setup.Options = *options;

    // Every SD card and MMC device starts at 3.3 V where the host can signal
    // at it. A host that lists only 1.8 V has a slot whose I/O supply is
    // fixed at 1.8 V, where only an eMMC device can answer. A host that
    // lists neither breaks the host contract, and its first SetBus call
    // refuses the voltage, which fails setup as a host failure.
    card->Signal = SDBusSignal180;
    if ((host->Limits.SignalVoltages & SD_HOST_SIGNAL_330) != 0) {
        card->Signal = SDBusSignal330;
    }

    TRACE("%s: starting %s setup, media generation %u", SDCardLogName(card), __Names(card)->Card, generation);
    oserr = SDSequenceStart(
        &card->Setup.Sequence,
        host,
        __Names(card)->Sequence,
        steps,
        stepCount,
        __SetupDone,
        card
    );
    if (oserr != OS_EOK) {
        ERROR("%s: %s setup could not start: %u", SDCardLogName(card), __Names(card)->Card, oserr);
        card->State = SDCardStateFailed;
        return oserr;
    }
    return OS_EOK;
}

// Declared in card.h, because it cancels an SD setup and an MMC setup alike.
oserr_t
SDCardSetupCancel(
    _In_ SDCard_t* card)
{
    if (card == NULL) {
        return OS_EINVALPARAMS;
    }
    return SDSequenceCancel(&card->Setup.Sequence);
}
