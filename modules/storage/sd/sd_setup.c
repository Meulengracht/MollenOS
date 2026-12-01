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
 * SD card setup.
 *
 * Setup is one step table, g_setupSteps at the end of this file, run by the
 * step sequence runner (sequence.h). The table is the list of steps. Read it
 * from the top: each row is one command or one action, in the order of the
 * "SD sequence" in docs/sdhci-driver-design.md. Rows that MMC setup has as
 * well use the shared step functions of setup.h. Every other row has a pair
 * of small functions above the table. The Start function fills in the
 * command, and the Finish function reads the card's answer and picks the
 * next row. The comment above each pair says what the command does, what the
 * card answers and where each answer leads.
 *
 * Why the rows come in this order:
 * - Power off comes first. It is the only way to undo what an earlier setup
 *   left in the card, such as a raised clock, four data lines or 1.8 V
 *   signaling. CMD0 alone cannot.
 * - CMD8 comes before ACMD41, because its answer decides whether ACMD41 may
 *   offer high capacity (HCS). A device that answers neither of the two is
 *   no SD card, and setup ends with SDCardSetupNoCard so the slot can try
 *   MMC setup.
 * - Identification and the register reads run on one data line at the setup
 *   clock, where every card works.
 * - Four data lines come before high speed, and the clock is raised last,
 *   after CMD13 has shown that the card is ready with every change made.
 * - On every bus change the card switches first and the host follows,
 *   because the card changes its lines only after it has answered.
 *
 * The four-line and the high speed steps run only when the card, the host
 * and the setup options allow them. A card that turns a feature down while
 * its state is known to be unchanged keeps the slower setting, and setup goes
 * on. A failure that leaves the bus state unknown fails setup, and the result
 * names the feature (SDCardSetupBusWidthFailed or
 * SDCardSetupTimingFailed), so the caller can set the card up again
 * without it.
 *
 * Section numbers in parentheses refer to the SD Physical Layer Simplified
 * Specification.
 */

#include <ddk/utils.h>
#include "sd_commands.h"
#include "sd_setup.h"
#include "setup.h"

// Power cycle (6.4.1). After power off, the supply must stay below 0.5 V for
// at least 1 ms. How fast it falls depends on the capacitors on the board,
// so the wait is ten times that minimum.
#define __POWER_OFF_DELAY_US 10000U
// After power on, the supply may take up to 35 ms to ramp up to its working
// voltage. Once it is stable, the card needs another 1 ms and then at least
// 74 clock cycles on the bus before its first command.
#define __POWER_RAMP_US      35000U
#define __POWER_STABLE_US    1000U
#define __POWER_UP_CLOCKS    74U

// Longest wait for a register read: the 8 SCR bytes, the 64 bytes of SD
// status or the 64 bytes of switch status. A card starts sending read data
// within 100 ms (4.6.2.1), and CMD6 also has its switch status ready within
// 100 ms (4.3.10.1). Sending 64 bytes with their CRC on one data line takes
// under 3 ms at 200 kHz. 150 ms covers both with room for the worker.
#define __READ_TIMEOUT_US    150000U

// After the switch status of CMD6 in switch mode, the card needs 8 clock
// cycles before the host may use the new timing (4.3.10.4).
#define __SWITCH_CLOCKS      8U

// Number of CMD3 answers accepted before a card that keeps publishing the
// reserved address 0 fails setup.
#define __RELATIVE_ADDRESS_ATTEMPTS 3U

// Rows of g_setupSteps, in table order. GoTo verdicts use these names.
enum __SetupStep {
    __StepPowerOff,
    __StepPowerOn,
    __StepGoIdle,
    __StepInterfaceCondition,
    __StepAppCommand,
    __StepOperatingCondition,
    __StepIdentify,
    __StepRelativeAddress,
    __StepCardData,
    __StepSelect,
    __StepBlockLength,
    __StepScrAppCommand,
    __StepScr,
    __StepWidthAppCommand,
    __StepBusWidth,
    __StepHostBusWidth,
    __StepSsrAppCommand,
    __StepSsr,
    __StepSwitchCheck,
    __StepSwitch,
    __StepSwitchWait,
    __StepHostTiming,
    __StepStatus,
    __StepWriteProtect,
    __StepDataClock,
    __StepCount
};

/////////////////////////////////////////////////////////////////////////////
// Helpers shared by the steps.

// Outcome of CMD55: as SDResultR1Status, and OS_EPROTOCOL when the card did
// not take the command as the start of an application command.
static oserr_t
__AppCommandStatus(
    _In_ const SDResult_t* result)
{
    oserr_t oserr;

    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if ((result->Response[0] & SD_R1_APP_CMD) == 0) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

// True while the device has answered neither CMD8 nor ACMD41, the two
// commands only SD cards know. Such a device is no SD card.
static bool
__NothingSdAnswered(
    _In_ const SDCard_t* card)
{
    return !card->Setup.InterfaceConditionAnswered &&
           !card->Setup.OperatingConditionAnswered;
}

// Time in microseconds that cycles clock cycles take at clockHz, rounded up.
// clockHz must be nonzero. SDSetupSetBus makes sure that card->ClockHz is.
static uint32_t
__ClockCyclesUs(
    _In_ uint32_t cycles,
    _In_ uint32_t clockHz)
{
    return (uint32_t)(((uint64_t)cycles * 1000000U + clockHz - 1U) / clockHz);
}

static uint32_t
__IfCondArgument(void)
{
    return SDIfCondArgument(SD_IF_COND_VOLTAGE_27_36, SD_IF_COND_CHECK_PATTERN);
}

/////////////////////////////////////////////////////////////////////////////
// Power cycle.

// Power off. No command. Stops the clock and removes card power, so the card
// loses all earlier state, such as a raised clock, four data lines or 1.8 V
// signaling, which CMD0 alone cannot undo. Then waits for the supply to
// discharge. The settings name the signaling voltage that setup starts with
// (SDCard_t.Signal), as every SetBus call does. Fails when the host cannot
// apply the settings.
static SDStart_t
__PowerOffStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    (void)request;
    oserr = SDSetupSetBus(card, 0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOff);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    return SDStartDelay(__POWER_OFF_DELAY_US);
}

// Power on. No command. Powers the card with one data line, default timing
// and the setup clock (400 kHz or less, SDSetupApplySetupBus). Then waits
// for the supply to ramp up, for 1 ms, and for 74 clock cycles at the clock
// the host selected, before the card may get its first command. Fails when
// the host has no clock rate of 400 kHz or below, or cannot apply the
// settings.
static SDStart_t
__PowerOnStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    (void)request;
    oserr = SDSetupApplySetupBus(card);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    return SDStartDelay(__POWER_RAMP_US + __POWER_STABLE_US +
                        __ClockCyclesUs(__POWER_UP_CLOCKS, card->ClockHz));
}

/////////////////////////////////////////////////////////////////////////////
// Card version.

// CMD8 SEND_IF_COND. Tells the card the supply voltage (2.7 to 3.6 V) and
// sends a check pattern. A card that follows version 2.00 or later of the
// specification repeats both in its answer (R7).
// - Correct echo: a version 2 card, which may be high capacity. Go on.
// - No answer: a version 1 card, which does not know CMD8. Go on, and treat
//   it as standard capacity: HCS stays clear in ACMD41.
// - Wrong echo: the card cannot work at this voltage or the answer is
//   corrupt. Fail.
// - Any other error, such as a CRC error: fail.
static SDStart_t
__InterfaceConditionStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDSetupPrepareCommand(context, request, SD_CMD_SEND_IF_COND, __IfCondArgument(), SDResponseR7);
    return SDStartSubmit();
}

static SDVerdict_t
__InterfaceConditionFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    uint32_t  echo;

    if (SDResultNoAnswer(result)) {
        return SDVerdictNext();
    }
    if (result->Status != OS_EOK) {
        return SDVerdictFail(result->Status);
    }

    echo = result->Response[0] & SD_IF_COND_ECHO_MASK;
    if (echo != (__IfCondArgument() & SD_IF_COND_ECHO_MASK)) {
        return SDVerdictFail(OS_EPROTOCOL);
    }
    card->Setup.InterfaceConditionAnswered = true;
    return SDVerdictNext();
}

/////////////////////////////////////////////////////////////////////////////
// Card power up.

// CMD55 APP_CMD, sent before every ACMD41 attempt. Tells the card that the
// next command is an application command. The card has no address yet, so
// the argument is zero. The answer (R1) must have APP_CMD set.
// - APP_CMD set: go on with ACMD41.
// - No answer, or no APP_CMD, while the device has answered neither CMD8 nor
//   ACMD41: the slot holds no SD card. End with OS_ENOENT, so the caller can
//   try eMMC. This is the normal outcome for an empty slot.
// - Any other error: fail.
static SDStart_t
__AppCommandStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDSetupPrepareCommand(context, request, SD_CMD_APP_CMD, 0, SDResponseR1);
    return SDStartSubmit();
}

static SDVerdict_t
__AppCommandFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    oserr = __AppCommandStatus(result);
    if (oserr == OS_EOK) {
        return SDVerdictNext();
    }
    if (__NothingSdAnswered(card) && (SDResultNoAnswer(result) || oserr == OS_EPROTOCOL)) {
        return SDVerdictEnd(OS_ENOENT);
    }
    return SDVerdictFail(oserr);
}

// The card is ready. CCS in its OCR says how it is addressed: in 512-byte
// sectors for a high capacity card, in bytes for a standard capacity card.
// Only a card that answered CMD8 can be high capacity.
static SDVerdict_t
__TakeAddressing(
    _In_ SDCard_t* card,
    _In_ uint32_t  ocr)
{
    if ((ocr & SD_OCR_CCS) == 0) {
        card->Addressing = SDCardAddressingBytes;
        return SDVerdictNext();
    }
    if (!card->Setup.InterfaceConditionAnswered) {
        return SDVerdictFail(OS_EPROTOCOL);
    }
    card->Addressing = SDCardAddressingSectors;
    return SDVerdictNext();
}

// ACMD41 SD_SEND_OP_COND. Starts the card's power up and asks whether it has
// finished. The argument holds the supply voltages the host can provide, and
// HCS when CMD8 showed a version 2 card (HCS tells the card that the host
// can handle high capacity cards). S18R stays clear, so the card keeps 3.3 V
// signaling. The answer (R3) is the card's operating conditions register.
// - READY clear: the card is still busy. Wait 10 ms and repeat from CMD55
//   (SDSetupRetryOperatingCondition), for at most about one second.
// - READY set: take the addressing mode from CCS and go on.
// - No answer while the device has not answered CMD8: no SD card, as for
//   CMD55 above.
// - Any other error: fail.
static SDStart_t
__OperatingConditionStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint32_t  voltages;
    bool      highCapacity;

    voltages = card->Host->Limits.SupplyVoltages & SD_OCR_VOLTAGE_MASK;
    if (voltages == 0) {
        return SDStartFail(OS_ENOTSUPPORTED);
    }

    highCapacity = card->Setup.InterfaceConditionAnswered;
    SDSetupPrepareCommand(
        card,
        request,
        SD_ACMD_SD_SEND_OP_COND,
        SDOpCondArgument(voltages, highCapacity),
        SDResponseR3
    );
    return SDStartSubmit();
}

static SDVerdict_t
__OperatingConditionFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    uint32_t  ocr;

    if (SDResultNoAnswer(result) && __NothingSdAnswered(card)) {
        return SDVerdictEnd(OS_ENOENT);
    }
    if (result->Status != OS_EOK) {
        return SDVerdictFail(result->Status);
    }

    card->Setup.OperatingConditionAnswered = true;
    ocr = result->Response[0];
    if ((ocr & SD_OCR_READY) == 0) {
        return SDSetupRetryOperatingCondition(card, __StepAppCommand);
    }
    return __TakeAddressing(card, ocr);
}

/////////////////////////////////////////////////////////////////////////////
// Identification.

// CMD3 SEND_RELATIVE_ADDR. The card picks a relative address and publishes it
// in its answer (R6). Later commands name the card by this address. Address 0
// is reserved, because CMD7 with 0 deselects every card. A card that
// publishes 0 is asked again, as the specification allows, up to three
// answers in total. The answer also holds a short status. The host does
// not check it for R6, so this step fails on its ERROR bit itself.
static SDStart_t
__RelativeAddressStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDSetupPrepareCommand(context, request, SD_CMD_SEND_RELATIVE_ADDR, 0, SDResponseR6);
    return SDStartSubmit();
}

static SDVerdict_t
__RelativeAddressFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    uint16_t  address;

    if (result->Status != OS_EOK) {
        return SDVerdictFail(result->Status);
    }
    if ((result->Response[0] & SD_R6_ERROR) != 0) {
        return SDVerdictFail(OS_EDEVFAULT);
    }

    card->Setup.RelativeAddressAttempts++;
    address = SDR6RelativeAddress(result->Response[0]);
    if (address != 0) {
        card->RelativeAddress = address;
        return SDVerdictNext();
    }
    if (card->Setup.RelativeAddressAttempts >= __RELATIVE_ADDRESS_ATTEMPTS) {
        return SDVerdictFail(OS_EPROTOCOL);
    }
    return SDVerdictGoTo(__StepRelativeAddress, 0);
}

// CMD9 SEND_CSD, started by SDSetupCardDataStart. The card sends its card
// specific data register (R2), which holds the capacity. The decoder rejects
// register versions it does not know, such as SDUC cards, and inconsistent
// sizes. The register version must also match the addressing ACMD41
// reported: version 2 for sector addressing, version 1 for byte addressing.
// Any mismatch or error fails the step.
static SDVerdict_t
__CardDataFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    uint8_t   expectedVersion;
    oserr_t   oserr;

    if (result->Status != OS_EOK) {
        return SDVerdictFail(result->Status);
    }
    oserr = SDCsdDecode(result->Response, &card->SDRegisters.Csd);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }

    expectedVersion = SD_CSD_VERSION_1;
    if (card->Addressing == SDCardAddressingSectors) {
        expectedVersion = SD_CSD_VERSION_2;
    }
    if (card->SDRegisters.Csd.Structure != expectedVersion) {
        return SDVerdictFail(OS_EPROTOCOL);
    }
    card->SectorCount = card->SDRegisters.Csd.SectorCount;
    return SDVerdictNext();
}

/////////////////////////////////////////////////////////////////////////////
// Configuration register.

// Fills in CMD55 APP_CMD for a card that has its address. The argument
// carries the address.
static void
__PrepareAppCommand(
    _In_ SDCard_t*    card,
    _In_ SDRequest_t* request)
{
    SDSetupPrepareCommand(
        card,
        request,
        SD_CMD_APP_CMD,
        SDRelativeAddressArgument(card->RelativeAddress),
        SDResponseR1
    );
}

// CMD55 APP_CMD before ACMD51. The card has its address now, and the argument
// carries it. The answer must have APP_CMD set. Fails otherwise.
static SDStart_t
__ScrAppCommandStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    __PrepareAppCommand(context, request);
    return SDStartSubmit();
}

// Finish of every CMD55 before an application command that setup needs:
// go on when the card took it as an application command, fail otherwise.
static SDVerdict_t
__AddressedAppCommandFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    oserr_t oserr;

    (void)context;
    oserr = __AppCommandStatus(result);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }
    return SDVerdictNext();
}

// ACMD51 SEND_SCR. The card sends its 8-byte configuration register as a data
// read on one line. It lists the bus widths and optional commands the card
// supports, and the specification version, which the four-line and high
// speed steps need. The bytes arrive in the host's control buffer and are
// decoded only after the read has completed and a memory barrier
// (SDSetupControlData). Fails on any error or on a register the decoder
// rejects.
static SDStart_t
__ScrStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    return SDSetupStartControlRead(context, request, SD_ACMD_SEND_SCR, 0, SD_SCR_SIZE, __READ_TIMEOUT_US);
}

static SDVerdict_t
__ScrFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }

    oserr = SDScrDecode(SDSetupControlData(card), &card->SDRegisters.Scr);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }
    return SDVerdictNext();
}

/////////////////////////////////////////////////////////////////////////////
// Four data lines.

// Whether setup may switch to four data lines: the SCR lists them, the slot
// is wired for them and the setup options do not limit the width to one
// line. The limit of four lines is meant for MMC devices and changes nothing
// on SD, where four lines are the most.
static bool
__FourLinesAllowed(
    _In_ const SDCard_t* card)
{
    return (card->SDRegisters.Scr.BusWidths & SD_SCR_BUS_WIDTH_4) != 0 &&
           (card->Host->Limits.BusWidths & SD_HOST_BUS_WIDTH_4) != 0 &&
           card->Setup.Options.WidthLimit != SDCardWidthLimitOneLine;
}

// True when the card turned a command down without carrying it out. Either
// it sent no answer at all, which is how a card treats a command it does not
// know (a card always answers a command it carries out), or it answered with
// an error bit in its card status.
static bool
__Refused(
    _In_ const SDResult_t* result)
{
    return SDResultNoAnswer(result) || (result->Status == OS_EOK && result->CardErrors != 0);
}

// The card turned the switch to four data lines down before anything changed.
// Card and host are both still at one line, so setup goes on at one line
// with the high speed steps. Later failures no longer count against the
// width.
static SDVerdict_t
__KeepOneLine(
    _In_ SDCard_t*         card,
    _In_ const char*       command,
    _In_ const SDResult_t* result)
{
    WARNING("SD: the card refused %s (status %u, card status 0x%08x), staying at one data line",
            command, result->Status, result->Response[0]);
    card->Setup.Part = SDCardSetupPartBasic;
    return SDVerdictGoTo(__StepSwitchCheck, 0);
}

// CMD55 APP_CMD before ACMD6. Runs only when four data lines are allowed
// (__FourLinesAllowed). Otherwise this step and the other four-line steps
// are skipped. From here on, a failed command fails setup with
// SDCardSetupBusWidthFailed.
// - APP_CMD set: go on with ACMD6.
// - No answer, an error bit in the card status, or APP_CMD clear: the card
//   did not take the command, and nothing has changed. Stay at one data line
//   and go on with high speed (WARNING).
// - Any other error, such as a CRC error: fail.
static SDStart_t
__WidthAppCommandStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (!__FourLinesAllowed(card)) {
        return SDStartSkip();
    }
    card->Setup.Part = SDCardSetupPartBusWidth;
    __PrepareAppCommand(card, request);
    return SDStartSubmit();
}

static SDVerdict_t
__WidthAppCommandFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    oserr = __AppCommandStatus(result);
    if (oserr == OS_EOK) {
        return SDVerdictNext();
    }
    if (__Refused(result) || oserr == OS_EPROTOCOL) {
        return __KeepOneLine(card, "CMD55 before ACMD6", result);
    }
    return SDVerdictFail(oserr);
}

// ACMD6 SET_BUS_WIDTH. Tells the card to use four data lines (R1). The card
// switches first and the host follows in the next step, because the card
// changes its lines only after it has answered on the CMD line.
// - Accepted: go on and switch the host.
// - No answer, or an error bit in the card status: the card did not carry
//   the command out and still uses one line. Stay at one data line and go
//   on with high speed (WARNING).
// - Any other error, such as a CRC error in the answer: the card may have
//   switched. Fail.
static SDStart_t
__BusWidthStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (!__FourLinesAllowed(card)) {
        return SDStartSkip();
    }
    SDSetupPrepareCommand(card, request, SD_ACMD_SET_BUS_WIDTH, SD_BUS_WIDTH_ARGUMENT_4, SDResponseR1);
    return SDStartSubmit();
}

static SDVerdict_t
__BusWidthFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    oserr = SDResultR1Status(result);
    if (oserr == OS_EOK) {
        return SDVerdictNext();
    }
    if (__Refused(result)) {
        return __KeepOneLine(card, "ACMD6", result);
    }
    return SDVerdictFail(oserr);
}

// Host bus width. No command. Switches the host to four data lines at the
// setup clock, with default timing. The card has already switched, so a
// failure leaves card and host at different widths. Setup then fails as a
// host failure, and the card must be set up again from power off (SetBus in
// host.h).
static SDStart_t
__HostBusWidthStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    (void)request;
    if (!__FourLinesAllowed(card)) {
        return SDStartSkip();
    }
    oserr = SDSetupSetBus(card, card->ClockHz, SDBusWidth4, SDBusTimingDefault, SDBusPowerOn);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    return SDStartNoCommand();
}

// CMD55 APP_CMD before ACMD13. Runs only after the switch to four lines. The
// answer must have APP_CMD set. Fails otherwise.
static SDStart_t
__SsrAppCommandStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (card->Width != SDBusWidth4) {
        return SDStartSkip();
    }
    __PrepareAppCommand(card, request);
    return SDStartSubmit();
}

// ACMD13 SD_STATUS. The card sends its 64-byte SD status as a data read. The
// SD status is a block of card state, and its DAT_BUS_WIDTH field says how
// many data lines the card uses. This is the first data transfer on four
// lines, so a line that is not wired, or wired badly, shows up here.
// - DAT_BUS_WIDTH says four lines: the switch worked. Go on with high speed.
// - DAT_BUS_WIDTH says one line (WARNING), any error, or a block the decoder
//   rejects: card and host may disagree. Fail.
static SDStart_t
__SsrStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (card->Width != SDBusWidth4) {
        return SDStartSkip();
    }
    return SDSetupStartControlRead(card, request, SD_ACMD_SD_STATUS, 0, SD_SSR_SIZE, __READ_TIMEOUT_US);
}

static SDVerdict_t
__SsrFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    SDSsr_t   status;
    oserr_t   oserr;

    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }

    oserr = SDSsrDecode(SDSetupControlData(card), &status);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }

    if (status.BusWidth != SD_SSR_BUS_WIDTH_4) {
        WARNING("SD: the SD status reports bus width %u after the switch to four data lines", status.BusWidth);
        return SDVerdictFail(OS_EPROTOCOL);
    }
    TRACE("SD: card and host use four data lines");
    return SDVerdictNext();
}

/////////////////////////////////////////////////////////////////////////////
// High speed.

// Whether setup may try high speed: the host lists it and the setup options
// do not block it (SDSetupTimingAllowed), and the card follows version 1.10
// or later and is in command class 10 (both needed for CMD6). Firmware
// timing hints, such as cap-sd-highspeed, are only logged (firmware.h). The
// host's capability decides.
static bool
__HighSpeedAllowed(
    _In_ const SDCard_t* card)
{
    return SDSetupTimingAllowed(card, SDBusTimingHighSpeed) &&
           card->SDRegisters.Scr.SpecVersion >= SD_SCR_SPEC_VERSION_1_10 &&
           (card->SDRegisters.Csd.CommandClasses & SD_CSD_CLASS_SWITCH) != 0;
}

// The card stays at default speed, and its timing is known to be unchanged.
// Later failures count against the width again when the card uses four
// lines, as if high speed had not been tried.
static SDVerdict_t
__StayAtDefaultSpeed(
    _In_ SDCard_t* card)
{
    card->Setup.Part = card->Width == SDBusWidth4 ? SDCardSetupPartBusWidth : SDCardSetupPartBasic;
    return SDVerdictGoTo(__StepStatus, 0);
}

// CMD6 SWITCH_FUNC in check mode. Asks, without changing anything, whether
// the card can select function 1 (high speed) of function group 1 (the
// access mode). Every other group is left as it is. The card answers R1 and
// sends its 64-byte switch status as a data read. Runs only when high speed
// is allowed (__HighSpeedAllowed). Otherwise this step and the other high
// speed steps are skipped. From here on, a failed command fails setup with
// SDCardSetupTimingFailed for high speed.
// - High speed supported and would be selected: go on with switch mode.
// - High speed not offered (TRACE, a normal card without high speed), no
//   answer or an error bit in the card status (WARNING), or a status block
//   the decoder rejects (WARNING): check mode changed nothing. Stay at
//   default speed.
// - Any other error, such as a data CRC error or a data timeout: the card
//   may still be sending the block. Fail.
static SDStart_t
__SwitchCheckStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (!__HighSpeedAllowed(card)) {
        return SDStartSkip();
    }

    SDSetupBeginTimingPart(card, SDBusTimingHighSpeed);
    return SDSetupStartControlRead(
        card,
        request,
        SD_CMD_SWITCH_FUNC,
        SDSwitchGroup1Argument(SD_SWITCH_MODE_CHECK, SD_SWITCH_ACCESS_HIGH_SPEED),
        SD_SWITCH_STATUS_SIZE,
        __READ_TIMEOUT_US
    );
}

static SDVerdict_t
__SwitchCheckFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t*        card = context;
    SDSwitchStatus_t status;
    oserr_t          oserr;

    if (__Refused(result)) {
        WARNING("SD: the card refused CMD6 in check mode (status %u, card status 0x%08x), staying at default speed",
                result->Status, result->Response[0]);
        return __StayAtDefaultSpeed(card);
    }

    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }

    oserr = SDSwitchStatusDecode(SDSetupControlData(card), &status);
    if (oserr != OS_EOK) {
        WARNING("SD: the switch status of CMD6 in check mode was rejected: %u, staying at default speed", oserr);
        return __StayAtDefaultSpeed(card);
    }
    if ((status.Group1Support & (1U << SD_SWITCH_ACCESS_HIGH_SPEED)) == 0 ||
        status.Group1Selection != SD_SWITCH_ACCESS_HIGH_SPEED) {
        TRACE("SD: the card offers no high speed (group 1 support 0x%04x, selection %u), staying at default speed",
              status.Group1Support, status.Group1Selection);
        return __StayAtDefaultSpeed(card);
    }
    return SDVerdictNext();
}

// CMD6 SWITCH_FUNC in switch mode. Selects function 1 (high speed) of group
// 1, every other group left as it is. The card answers R1 and sends the
// switch status again, now with the function it has selected.
// - Function 1 selected: the card uses high-speed timing. Go on and wait
//   before the host follows.
// - The error value (0xF): the card could not switch and stays at default
//   speed. Stay at default speed (WARNING).
// - Any error, a status block the decoder rejects, or another function: the
//   card's timing is not known. Fail.
static SDStart_t
__SwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (!__HighSpeedAllowed(card)) {
        return SDStartSkip();
    }
    return SDSetupStartControlRead(
        card,
        request,
        SD_CMD_SWITCH_FUNC,
        SDSwitchGroup1Argument(SD_SWITCH_MODE_SWITCH, SD_SWITCH_ACCESS_HIGH_SPEED),
        SD_SWITCH_STATUS_SIZE,
        __READ_TIMEOUT_US
    );
}

static SDVerdict_t
__SwitchFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t*        card = context;
    SDSwitchStatus_t status;
    oserr_t          oserr;

    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }

    oserr = SDSwitchStatusDecode(SDSetupControlData(card), &status);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }

    if (status.Group1Selection == SD_SWITCH_FUNCTION_ERROR) {
        WARNING("SD: the card could not switch to high speed, staying at default speed");
        return __StayAtDefaultSpeed(card);
    }
    if (status.Group1Selection != SD_SWITCH_ACCESS_HIGH_SPEED) {
        WARNING("SD: the switch status of CMD6 in switch mode reports function %u instead of high speed",
                status.Group1Selection);
        return SDVerdictFail(OS_EPROTOCOL);
    }
    return SDVerdictNext();
}

// Switch wait. No command. The card needs 8 clock cycles after the switch
// status before the host may use the new timing. Waits that long at the
// current clock.
static SDStart_t
__SwitchWaitStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    (void)request;
    if (!__HighSpeedAllowed(card)) {
        return SDStartSkip();
    }
    return SDStartDelay(__ClockCyclesUs(__SWITCH_CLOCKS, card->ClockHz));
}

// Host timing. No command. Switches the host to high-speed timing, still at
// the setup clock and with the current bus width. The clock is raised only
// in the last step, after CMD13. The card has already switched, so a failure
// leaves card and host at different timings. Setup then fails as a host
// failure, and the card must be set up again from power off.
static SDStart_t
__HostTimingStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    (void)request;
    if (!__HighSpeedAllowed(card)) {
        return SDStartSkip();
    }
    oserr = SDSetupSetBus(card, card->ClockHz, card->Width, SDBusTimingHighSpeed, SDBusPowerOn);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    TRACE("SD: card and host use high-speed timing");
    return SDStartNoCommand();
}

/////////////////////////////////////////////////////////////////////////////
// Final clock.

// Data clock. No command. Raises the card clock from the setup rate to the
// data rate of the timing in use, 25 MHz at default speed or 50 MHz at high
// speed, or to the lower limit of the setup options (SDSetupDataClockStart).
static SDStart_t
__DataClockStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint32_t  timingClockHz = SD_CARD_DEFAULT_SPEED_CLOCK_HZ;

    (void)request;
    if (card->Timing == SDBusTimingHighSpeed) {
        timingClockHz = SD_CARD_HIGH_SPEED_CLOCK_HZ;
    }
    return SDSetupDataClockStart(card, timingClockHz);
}

/////////////////////////////////////////////////////////////////////////////
// The setup sequence, one row per step, in the order they run. Rows without
// a Finish function send no command. When a Start function fails, no command
// reached the card, and setup reports SDCardSetupHostFailed. The SDSetup*
// functions are shared with MMC setup (setup.h). CMD13 (SDSetupStatusFinish)
// confirms that the card is in the transfer state and ready for data. A
// failure there counts against the last feature that changed the bus
// (SDCardSetupPart).

static const SDStep_t g_setupSteps[] = {
    [__StepPowerOff]           = { "power off",                __PowerOffStart,           NULL },
    [__StepPowerOn]            = { "power on",                 __PowerOnStart,            NULL },
    [__StepGoIdle]             = { "CMD0 GO_IDLE_STATE",       SDSetupGoIdleStart,        SDSetupGoIdleFinish },
    [__StepInterfaceCondition] = { "CMD8 SEND_IF_COND",        __InterfaceConditionStart, __InterfaceConditionFinish },
    [__StepAppCommand]         = { "CMD55 APP_CMD for ACMD41", __AppCommandStart,         __AppCommandFinish },
    [__StepOperatingCondition] = { "ACMD41 SD_SEND_OP_COND",   __OperatingConditionStart, __OperatingConditionFinish },
    [__StepIdentify]           = { "CMD2 ALL_SEND_CID",        SDSetupIdentifyStart,      SDSetupIdentifyFinish },
    [__StepRelativeAddress]    = { "CMD3 SEND_RELATIVE_ADDR",  __RelativeAddressStart,    __RelativeAddressFinish },
    [__StepCardData]           = { "CMD9 SEND_CSD",            SDSetupCardDataStart,      __CardDataFinish },
    [__StepSelect]             = { "CMD7 SELECT_CARD",         SDSetupSelectStart,        SDSetupAcceptedFinish },
    [__StepBlockLength]        = { "CMD16 SET_BLOCKLEN",       SDSetupBlockLengthStart,   SDSetupAcceptedFinish },
    [__StepScrAppCommand]      = { "CMD55 APP_CMD for ACMD51", __ScrAppCommandStart,      __AddressedAppCommandFinish },
    [__StepScr]                = { "ACMD51 SEND_SCR",          __ScrStart,                __ScrFinish },
    [__StepWidthAppCommand]    = { "CMD55 APP_CMD for ACMD6",  __WidthAppCommandStart,    __WidthAppCommandFinish },
    [__StepBusWidth]           = { "ACMD6 SET_BUS_WIDTH",      __BusWidthStart,           __BusWidthFinish },
    [__StepHostBusWidth]       = { "host bus width",           __HostBusWidthStart,       NULL },
    [__StepSsrAppCommand]      = { "CMD55 APP_CMD for ACMD13", __SsrAppCommandStart,      __AddressedAppCommandFinish },
    [__StepSsr]                = { "ACMD13 SD_STATUS",         __SsrStart,                __SsrFinish },
    [__StepSwitchCheck]        = { "CMD6 SWITCH_FUNC check",   __SwitchCheckStart,        __SwitchCheckFinish },
    [__StepSwitch]             = { "CMD6 SWITCH_FUNC switch",  __SwitchStart,             __SwitchFinish },
    [__StepSwitchWait]         = { "switch wait",              __SwitchWaitStart,         NULL },
    [__StepHostTiming]         = { "host timing",              __HostTimingStart,         NULL },
    [__StepStatus]             = { "CMD13 SEND_STATUS",        SDSetupStatusStart,        SDSetupStatusFinish },
    [__StepWriteProtect]       = { "write protect",            SDSetupWriteProtectStart,  NULL },
    [__StepDataClock]          = { "data clock",               __DataClockStart,          NULL },
};

// The rows are placed by their enum value, so the table and the enum cannot
// disagree about order. This catches a row added to one but not the other.
// A row missing in the middle is caught by SDSequenceStart, which rejects
// rows without a Name or Start function.
_Static_assert(sizeof(g_setupSteps) / sizeof(g_setupSteps[0]) == __StepCount,
               "g_setupSteps needs exactly one row per __SetupStep value");

/////////////////////////////////////////////////////////////////////////////
// Setup entry points.

oserr_t
SDCardSetup(
    _In_ SDCard_t*         card,
    _In_ SDHost_t*         host,
    _In_ SDCardSetupDoneFn done,
    _In_ void*             context)
{
    static const SDCardSetupOptions_t defaultOptions = { 0 };

    return SDCardSetupWithOptions(card, host, &defaultOptions, done, context);
}

oserr_t
SDCardSetupWithOptions(
    _In_ SDCard_t*                   card,
    _In_ SDHost_t*                   host,
    _In_ const SDCardSetupOptions_t* options,
    _In_ SDCardSetupDoneFn           done,
    _In_ void*                       context)
{
    return SDSetupBegin(card, host, options, done, context, SDCardKindSd, g_setupSteps, __StepCount);
}
