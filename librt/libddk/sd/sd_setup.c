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
 *   offer high capacity (HCS) and ask for 1.8 V (S18R). A device that
 *   answers neither of the two is no SD card, and setup ends with
 *   SDCardSetupNoCard so the slot can try MMC setup.
 * - The switch to 1.8 V (CMD11 and the rows after it) comes right after
 *   ACMD41 and before CMD2, because the card accepts CMD11 only there. Linux
 *   switches at the same point (mmc_sd_get_cid). The host follows the card:
 *   the card answers CMD11 and holds DAT0 low, the host stops the clock and
 *   moves its lines to 1.8 V, and once the clock runs again the card lets
 *   DAT0 go high. After the switch the bus runs at default timing at 1.8 V.
 * - Identification and the register reads run on one data line at the setup
 *   clock, where every card works.
 * - Four data lines come before the timing, because every SD UHS timing
 *   needs four lines. The clock is raised after CMD13 has shown that the
 *   card is ready with every change made.
 * - Tuning comes last, only at a timing the host tunes at. It needs the
 *   final clock, and every SetBus call drops its result (host.h), so no
 *   SetBus call may follow it.
 * - On every bus change the card switches first and the host follows,
 *   because the card changes its lines only after it has answered.
 *
 * The 1.8 V, four-line and timing steps run only when the card, the host and
 * the setup options allow them. A card that turns a feature down while its
 * state is known to be unchanged keeps the slower setting, and setup goes
 * on. A failure that leaves the bus state unknown fails setup, and the result
 * names the feature (SDCardSetupSignalFailed, SDCardSetupBusWidthFailed or
 * SDCardSetupTimingFailed), so the caller can set the card up again without
 * it.
 *
 * Section numbers in parentheses refer to the SD Physical Layer Simplified
 * Specification.
 */

#include <ddk/utils.h>
#include <ddk/sd/sd_commands.h>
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

// Waits of the switch to 1.8 V, as Linux has them in mmc_set_uhs_voltage and
// mmc_host_set_uhs_voltage (drivers/mmc/core/core.c):
// - The card drives DAT0 low right after its CMD11 answer. Linux waits 1 ms
//   to be sure before it checks.
// - The clock stays stopped while the lines change. Linux keeps it stopped
//   for 10 ms, and its comment says the card needs 5 ms.
// - Once the clock runs again, Linux waits 1 ms before it checks that the
//   card has let DAT0 go high.
#define __VOLTAGE_SWITCH_LOW_WAIT_US   1000U
#define __VOLTAGE_SWITCH_CLOCK_OFF_US  10000U
#define __VOLTAGE_SWITCH_HIGH_WAIT_US  1000U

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
    __StepVoltageSwitch,
    __StepLinesLow,
    __StepHostSignal,
    __StepSignalClock,
    __StepLinesHigh,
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
    __StepTuning,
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

// True once the card has switched its lines to 1.8 V in this setup. A host
// that lists 3.3 V starts every setup there (SDSetupBegin), so on such a
// host 1.8 V can only come from the switch.
static bool
__SwitchedTo180(
    _In_ const SDCard_t* card)
{
    return card->Signal == SDBusSignal180 &&
           (card->Host->Limits.SignalVoltages & SD_HOST_SIGNAL_330) != 0;
}

// Part that a failure counts against while no feature part runs. After the
// switch to 1.8 V that is the signal part, so a card that fails at 1.8 V is
// set up at 3.3 V the next time. Before it, or without it, the basic part.
static enum SDCardSetupPart
__BasePart(
    _In_ const SDCard_t* card)
{
    if (__SwitchedTo180(card)) {
        return SDCardSetupPartSignal;
    }
    return SDCardSetupPartBasic;
}

// Reads the data line levels for the checks of the switch to 1.8 V. A host
// that lists both voltages must provide GetDataLines (host.h), so a host
// without it breaks the contract and fails the step as a host failure.
static oserr_t
__ReadDataLines(
    _In_  SDCard_t* card,
    _Out_ uint32_t* linesOut)
{
    SDHost_t* host = card->Host;
    oserr_t   oserr;

    if (host->Operations->GetDataLines == NULL) {
        ERROR("SD: the host lists both signaling voltages but cannot read the data lines");
        return OS_ENOTSUPPORTED;
    }
    oserr = host->Operations->GetDataLines(host, linesOut);
    if (oserr != OS_EOK) {
        ERROR("SD: reading the data lines failed: %u", oserr);
        return oserr;
    }
    return OS_EOK;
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

// Whether ACMD41 asks the card to switch to 1.8 V (S18R). All of this must
// hold:
// - The host lists both voltages, so it can switch its lines.
// - The card answered CMD8. A version 1 card has no 1.8 V signaling.
// - Four data lines are possible: the slot is wired for them and the setup
//   options allow them. Every SD UHS timing needs four lines.
// - At least one of SDR50, DDR50 and SDR104 is allowed by the host and the
//   options (SDSetupTimingAllowed). SDR12 and SDR25 alone are no reason to
//   switch, because they are no faster than default speed and high speed
//   at 3.3 V.
// The answer is the same in the Start and the Finish of ACMD41, because
// nothing it reads changes in between.
static bool
__SignalSwitchAllowed(
    _In_ const SDCard_t* card)
{
    const SDHostLimits_t* limits = &card->Host->Limits;
    uint32_t              bothVoltages = SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180;

    if ((limits->SignalVoltages & bothVoltages) != bothVoltages) {
        return false;
    }
    if (!card->Setup.InterfaceConditionAnswered) {
        return false;
    }
    if ((limits->BusWidths & SD_HOST_BUS_WIDTH_4) == 0 ||
        card->Setup.Options.WidthLimit == SDCardWidthLimitOneLine) {
        return false;
    }
    return SDSetupTimingAllowed(card, SDBusTimingSdSdr50) ||
           SDSetupTimingAllowed(card, SDBusTimingSdDdr50) ||
           SDSetupTimingAllowed(card, SDBusTimingSdSdr104);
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
// finished. The argument holds the supply voltages the host can provide, HCS
// when CMD8 showed a version 2 card (HCS tells the card that the host can
// handle high capacity cards), and S18R when setup may switch the lines to
// 1.8 V (__SignalSwitchAllowed). XPC stays clear. Linux sets it when the host
// can supply more than 150 mA (mmc_sd_get_cid), and the host contract has
// no field for the host's current. The answer (R3) is the card's operating
// conditions register.
// - READY clear: the card is still busy. Wait 10 ms and repeat from CMD55
//   (SDSetupRetryOperatingCondition), for at most about one second.
// - READY set: take the addressing mode from CCS. Then, when S18R was sent
//   and the card set S18A, go on with the switch to 1.8 V (CMD11).
//   Otherwise skip the switch rows and go on with CMD2 at 3.3 V. S18A alone
//   is enough, as in Linux. Its comment in mmc_sd_get_cid says that S18A is
//   valid only together with CCS by the specification, and that Linux
//   deviates from that on purpose, so standard capacity cards can use UHS-I
//   too.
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
        SDOpCondArgument(voltages, highCapacity, __SignalSwitchAllowed(card)),
        SDResponseR3
    );
    return SDStartSubmit();
}

static SDVerdict_t
__OperatingConditionFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t*   card = context;
    SDVerdict_t verdict;
    uint32_t    ocr;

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

    verdict = __TakeAddressing(card, ocr);
    if (verdict.Kind != SDVerdictKindNext) {
        return verdict;
    }
    if (__SignalSwitchAllowed(card) && (ocr & SD_OCR_S18A) != 0) {
        TRACE("SD: the card accepts 1.8 V signaling, switching");
        return SDVerdictNext();
    }
    return SDVerdictGoTo(__StepIdentify, 0);
}

/////////////////////////////////////////////////////////////////////////////
// Switch to 1.8 V.
//
// These rows run only when ACMD41 asked for 1.8 V and the card accepted it
// (S18A). They follow mmc_set_uhs_voltage in Linux. From CMD11 on, the card
// may signal at 1.8 V while the host does not, and only a power cycle brings
// it back to 3.3 V. So every failure from CMD11 on that is the card's doing
// fails setup with SDCardSetupSignalFailed, and the slot sets the card up
// again at 3.3 V. A failed SetBus or GetDataLines call is a host failure, as
// everywhere else. The signal part also covers the steps after the switch
// until the four-line or the timing part begins (__BasePart).
//
// The switch is tried once per setup. Linux tries it up to ten times, with a
// power cycle after each failure, before it asks for 3.3 V. Here the slot
// sets the card up again after a failed switch anyway, and it then keeps the
// card at 3.3 V, so one try is enough.

// CMD11 VOLTAGE_SWITCH with argument 0. The card answers R1 at 3.3 V and
// then starts to switch its lines. From here on, a failure that is the
// card's doing fails setup with SDCardSetupSignalFailed.
// - Accepted: wait 1 ms, then check DAT0.
// - Any error, or an error bit in the card status: fail. The card may have
//   started the switch, so setup cannot go on at 3.3 V.
static SDStart_t
__VoltageSwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    card->Setup.Part = SDCardSetupPartSignal;
    SDSetupPrepareCommand(card, request, SD_CMD_VOLTAGE_SWITCH, 0, SDResponseR1);
    return SDStartSubmit();
}

static SDVerdict_t
__VoltageSwitchFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    oserr_t oserr;

    (void)context;
    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }
    return SDVerdictGoTo(__StepLinesLow, __VOLTAGE_SWITCH_LOW_WAIT_US);
}

// DAT0 low check. No command. After its CMD11 answer the card holds its
// lines low while it switches. Only DAT0 is read, as Linux does it
// (sdhci_card_busy reads the DAT0 level alone).
// - DAT0 low: the card is switching. Go on.
// - DAT0 high: the card did not start the switch (WARNING). Fail with
//   SDCardSetupSignalFailed.
// - The host cannot read the lines: a host failure.
static SDStart_t
__LinesLowStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint32_t  lines = 0;
    oserr_t   oserr;

    (void)request;
    oserr = __ReadDataLines(card, &lines);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    if ((lines & SD_DATA_LINE_DAT0) != 0) {
        WARNING("SD: DAT0 is high after CMD11 (lines 0x%x), the card did not start the switch to 1.8 V", lines);
        return SDStartCheckFailed(OS_EPROTOCOL);
    }
    return SDStartNoCommand();
}

// Host switch to 1.8 V. No command. One SetBus call with the clock stopped
// and 1.8 V named, which is a voltage switch by the host contract (SetBus in
// host.h): the host stops the clock and moves its lines to 1.8 V. The card
// layer passes 1.8 V in every SetBus call from now on (SDCard_t.Signal).
// Then waits 10 ms with the clock stopped. Fails when the host cannot apply
// the settings. The host's lines may then be at either voltage, and the
// card must be powered off before it is used again.
static SDStart_t
__HostSignalStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    (void)request;
    card->Signal = SDBusSignal180;
    oserr = SDSetupSetBus(card, 0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    return SDStartDelay(__VOLTAGE_SWITCH_CLOCK_OFF_US);
}

// Clock at 1.8 V. No command. Turns the setup clock on again, at default
// timing on one data line, now at 1.8 V. Default timing is valid at both
// voltages, and Linux also leaves the timing alone during the switch. The
// SD UHS timing comes later, after the switch to four lines. Then waits
// 1 ms before the card's lines are checked. Fails when the host has no
// clock of 400 kHz or below or cannot apply the settings.
static SDStart_t
__SignalClockStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint32_t  clockHz;
    oserr_t   oserr;

    (void)request;
    clockHz = SDSetupClockLimit(card);
    if (clockHz == 0) {
        return SDStartFail(OS_ENOTSUPPORTED);
    }
    oserr = SDSetupSetBus(card, clockHz, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    return SDStartDelay(__VOLTAGE_SWITCH_HIGH_WAIT_US);
}

// DAT0 high check. No command. A card that has switched lets its lines go
// high once the clock runs at 1.8 V. A card that failed holds them low.
// Only DAT0 is read, as for the low check.
// - DAT0 high: the switch worked. Go on with CMD2 at 1.8 V.
// - DAT0 low: the switch failed (WARNING). Fail with
//   SDCardSetupSignalFailed.
// - The host cannot read the lines: a host failure.
static SDStart_t
__LinesHighStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint32_t  lines = 0;
    oserr_t   oserr;

    (void)request;
    oserr = __ReadDataLines(card, &lines);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    if ((lines & SD_DATA_LINE_DAT0) == 0) {
        WARNING("SD: DAT0 stays low at 1.8 V (lines 0x%x), the switch to 1.8 V failed", lines);
        return SDStartCheckFailed(OS_EPROTOCOL);
    }
    TRACE("SD: card and host signal at 1.8 V");
    return SDStartNoCommand();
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
// supports, and the specification version, which the four-line and timing
// steps need. The bytes arrive in the host's control buffer and are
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
// with the timing steps. Later failures no longer count against the width,
// but against the part before it (__BasePart).
static SDVerdict_t
__KeepOneLine(
    _In_ SDCard_t*         card,
    _In_ const char*       command,
    _In_ const SDResult_t* result)
{
    WARNING("SD: the card refused %s (status %u, card status 0x%08x), staying at one data line",
            command, result->Status, result->Response[0]);
    card->Setup.Part = __BasePart(card);
    return SDVerdictGoTo(__StepSwitchCheck, 0);
}

// CMD55 APP_CMD before ACMD6. Runs only when four data lines are allowed
// (__FourLinesAllowed). Otherwise this step and the other four-line steps
// are skipped. From here on, a failed command fails setup with
// SDCardSetupBusWidthFailed.
// - APP_CMD set: go on with ACMD6.
// - No answer, an error bit in the card status, or APP_CMD clear: the card
//   did not take the command, and nothing has changed. Stay at one data line
//   and go on with the timing steps (WARNING).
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
//   on with the timing steps (WARNING).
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
// - DAT_BUS_WIDTH says four lines: the switch worked. Go on with the timing.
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
// Timing.
//
// One set of rows switches the card to a faster timing with CMD6 in function
// group 1 (the access mode): high speed at 3.3 V, or an SD UHS timing at
// 1.8 V. The rows run in the same order for both, as for high speed before:
// CMD6 in check mode, CMD6 in switch mode, the wait of 8 clock cycles, the
// host timing at the setup clock, CMD13, and the data clock last. Tuning
// follows only at a timing the host tunes at.
//
// The timings are tried from the fastest down, in Linux's order
// (sd_update_bus_speed_mode): SDR104, DDR50, SDR50, SDR25, SDR12 at 1.8 V,
// and high speed alone at 3.3 V. Check mode asks for the fastest timing that
// the host and the setup options allow (__WantedTiming). The card's answer
// lists every function of group 1 it supports, so the timing setup switches
// to is the fastest allowed timing the card supports (__OfferedTiming). SDR12
// is switched with CMD6 too (function 0), as sd_set_bus_speed_mode in Linux
// does, so it needs no row of its own. At 1.8 V every SD UHS timing needs four
// data lines. A card on one line at 1.8 V, because it refused ACMD6, stays at
// default timing at 25 MHz.
//
// Two other function groups stay at their defaults: the driver strength
// (group 3) and the power limit (group 4). Linux switches group 4 in
// sd_set_current_limit, at SDR50, SDR104 and DDR50 only, to the highest of
// 800, 600, 400 and 200 mA that both the card and the host's supply at its
// present voltage allow. The host contract has no field for the host's
// current today, so the card layer cannot make that choice. The card keeps
// the default limit, function 0, which is 200 mA (SD_SET_CURRENT_LIMIT_200 in
// Linux include/linux/mmc/card.h). Linux picks a driver strength other than
// the default only for a host that names one.

// The timings setup can switch an SD card to with CMD6, fastest first. At
// 3.3 V that is high speed alone. At 1.8 V it is the five SD UHS timings.
static const enum SDBusTiming g_highSpeedTimings[] = {
    SDBusTimingHighSpeed
};

static const enum SDBusTiming g_uhsTimings[] = {
    SDBusTimingSdSdr104,
    SDBusTimingSdDdr50,
    SDBusTimingSdSdr50,
    SDBusTimingSdSdr25,
    SDBusTimingSdSdr12
};

// The function of group 1 that selects a timing in CMD6.
static uint32_t
__SwitchFunction(
    _In_ enum SDBusTiming timing)
{
    switch (timing) {
        case SDBusTimingHighSpeed:
            return SD_SWITCH_ACCESS_HIGH_SPEED;
        case SDBusTimingSdSdr12:
            return SD_SWITCH_ACCESS_SDR12;
        case SDBusTimingSdSdr25:
            return SD_SWITCH_ACCESS_SDR25;
        case SDBusTimingSdSdr50:
            return SD_SWITCH_ACCESS_SDR50;
        case SDBusTimingSdDdr50:
            return SD_SWITCH_ACCESS_DDR50;
        case SDBusTimingSdSdr104:
            return SD_SWITCH_ACCESS_SDR104;
        default:
            return SD_SWITCH_ACCESS_DEFAULT;
    }
}

// Highest data clock of a timing: 25 MHz at default timing, at either
// voltage, and the rate of each faster timing (card.h).
static uint32_t
__TimingClockHz(
    _In_ enum SDBusTiming timing)
{
    switch (timing) {
        case SDBusTimingHighSpeed:
            return SD_CARD_HIGH_SPEED_CLOCK_HZ;
        case SDBusTimingSdSdr12:
            return SD_CARD_UHS_SDR12_CLOCK_HZ;
        case SDBusTimingSdSdr25:
            return SD_CARD_UHS_SDR25_CLOCK_HZ;
        case SDBusTimingSdSdr50:
            return SD_CARD_UHS_SDR50_CLOCK_HZ;
        case SDBusTimingSdDdr50:
            return SD_CARD_UHS_DDR50_CLOCK_HZ;
        case SDBusTimingSdSdr104:
            return SD_CARD_UHS_SDR104_CLOCK_HZ;
        default:
            return SD_CARD_DEFAULT_SPEED_CLOCK_HZ;
    }
}

// The timings this card may be switched to, fastest first, and their count
// in countOut. High speed at 3.3 V, the SD UHS timings at 1.8 V on four data
// lines, and none at 1.8 V on one line. None either for a card without CMD6:
// it needs version 1.10 or later of the specification and command class 10.
// Firmware timing hints, such as cap-sd-highspeed, are only logged
// (firmware.h). The host's capability decides.
static const enum SDBusTiming*
__TimingChoices(
    _In_  const SDCard_t* card,
    _Out_ unsigned int*   countOut)
{
    *countOut = 0;
    if (card->SDRegisters.Scr.SpecVersion < SD_SCR_SPEC_VERSION_1_10 ||
        (card->SDRegisters.Csd.CommandClasses & SD_CSD_CLASS_SWITCH) == 0) {
        return NULL;
    }
    if (!__SwitchedTo180(card)) {
        *countOut = sizeof(g_highSpeedTimings) / sizeof(g_highSpeedTimings[0]);
        return g_highSpeedTimings;
    }
    if (card->Width != SDBusWidth4) {
        return NULL;
    }
    *countOut = sizeof(g_uhsTimings) / sizeof(g_uhsTimings[0]);
    return g_uhsTimings;
}

// The timing that CMD6 in check mode asks for: the fastest of the choices
// that the host lists and the setup options do not block
// (SDSetupTimingAllowed). SDBusTimingDefault when there is none. Then the
// timing rows are skipped and the card stays at default timing. The answer
// stays the same while the timing rows run, because the voltage and the
// width are settled before the first of them.
static enum SDBusTiming
__WantedTiming(
    _In_ const SDCard_t* card)
{
    const enum SDBusTiming* choices;
    unsigned int            count;
    unsigned int            i;

    choices = __TimingChoices(card, &count);
    for (i = 0; i < count; i++) {
        if (SDSetupTimingAllowed(card, choices[i])) {
            return choices[i];
        }
    }
    return SDBusTimingDefault;
}

// The timing to switch to after the answer to check mode: the fastest of the
// allowed choices whose function the card lists as supported. For the timing
// check mode asked for, the card must also report that it would select it,
// so for high speed nothing changes from before. For a slower timing the
// switch mode answer decides. SDBusTimingDefault when the card supports none.
static enum SDBusTiming
__OfferedTiming(
    _In_ const SDCard_t*         card,
    _In_ const SDSwitchStatus_t* status)
{
    const enum SDBusTiming* choices;
    enum SDBusTiming        wanted = __WantedTiming(card);
    unsigned int            count;
    unsigned int            i;

    choices = __TimingChoices(card, &count);
    for (i = 0; i < count; i++) {
        uint32_t function = __SwitchFunction(choices[i]);

        if (!SDSetupTimingAllowed(card, choices[i])) {
            continue;
        }
        if ((status->Group1Support & (1U << function)) == 0) {
            continue;
        }
        if (choices[i] == wanted && status->Group1Selection != function) {
            continue;
        }
        return choices[i];
    }
    return SDBusTimingDefault;
}

// The card stays at default timing, and its timing is known to be unchanged.
// Later failures count against the width again when the card uses four
// lines, as if no timing had been tried, and otherwise against the part
// before the features (__BasePart).
static SDVerdict_t
__StayAtDefaultSpeed(
    _In_ SDCard_t* card)
{
    card->Setup.Part = card->Width == SDBusWidth4 ? SDCardSetupPartBusWidth : __BasePart(card);
    return SDVerdictGoTo(__StepStatus, 0);
}

// CMD6 SWITCH_FUNC in check mode. Asks, without changing anything, whether
// the card can select the function of the wanted timing (__WantedTiming) in
// function group 1 (the access mode). Every other group is left as it is.
// The card answers R1 and sends its 64-byte switch status as a data read.
// Runs only when a timing is wanted. Otherwise this step and the other
// timing steps are skipped. From here on, a failed command fails setup with
// SDCardSetupTimingFailed for the wanted timing.
// - The card supports an allowed timing (__OfferedTiming): count failures
//   against that timing from now on, and go on with switch mode.
// - It supports none (TRACE, a normal card without these timings), no
//   answer or an error bit in the card status (WARNING), or a status block
//   the decoder rejects (WARNING): check mode changed nothing. Stay at
//   default timing.
// - Any other error, such as a data CRC error or a data timeout: the card
//   may still be sending the block. Fail.
static SDStart_t
__SwitchCheckStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t*        card = context;
    enum SDBusTiming wanted = __WantedTiming(card);

    if (wanted == SDBusTimingDefault) {
        return SDStartSkip();
    }

    SDSetupBeginTimingPart(card, wanted);
    return SDSetupStartControlRead(
        card,
        request,
        SD_CMD_SWITCH_FUNC,
        SDSwitchGroup1Argument(SD_SWITCH_MODE_CHECK, __SwitchFunction(wanted)),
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
    enum SDBusTiming offered;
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

    offered = __OfferedTiming(card, &status);
    if (offered == SDBusTimingDefault) {
        TRACE("SD: the card offers none of the allowed timings (group 1 support 0x%04x, selection %u), "
              "staying at default speed",
              status.Group1Support, status.Group1Selection);
        return __StayAtDefaultSpeed(card);
    }
    SDSetupBeginTimingPart(card, offered);
    return SDVerdictNext();
}

// CMD6 SWITCH_FUNC in switch mode. Selects the function of the timing chosen
// in check mode (SDCardSetupState_t.SwitchTiming) in group 1, every other
// group left as it is. The card answers R1 and sends the switch status
// again, now with the function it has selected.
// - That function selected: the card uses the new timing. Go on and wait
//   before the host follows.
// - The error value (0xF): the card could not switch and stays at default
//   timing. Stay at default timing (WARNING).
// - Any error, a status block the decoder rejects, or another function: the
//   card's timing is not known. Fail.
static SDStart_t
__SwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (__WantedTiming(card) == SDBusTimingDefault) {
        return SDStartSkip();
    }
    return SDSetupStartControlRead(
        card,
        request,
        SD_CMD_SWITCH_FUNC,
        SDSwitchGroup1Argument(SD_SWITCH_MODE_SWITCH, __SwitchFunction(card->Setup.SwitchTiming)),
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
    enum SDBusTiming timing = card->Setup.SwitchTiming;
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
        WARNING("SD: the card could not switch to %s, staying at default speed", SDCardTimingText(timing));
        return __StayAtDefaultSpeed(card);
    }
    if (status.Group1Selection != __SwitchFunction(timing)) {
        WARNING("SD: the switch status of CMD6 in switch mode reports function %u instead of %s",
                status.Group1Selection, SDCardTimingText(timing));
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
    if (__WantedTiming(card) == SDBusTimingDefault) {
        return SDStartSkip();
    }
    return SDStartDelay(__ClockCyclesUs(__SWITCH_CLOCKS, card->ClockHz));
}

// Host timing. No command. Switches the host to the timing the card has
// switched to, still at the setup clock and with the current bus width. The
// clock is raised only in the data clock step, after CMD13. The card has
// already switched, so a failure leaves card and host at different timings.
// Setup then fails as a host failure, and the card must be set up again from
// power off.
static SDStart_t
__HostTimingStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t*        card = context;
    enum SDBusTiming timing = card->Setup.SwitchTiming;
    oserr_t          oserr;

    (void)request;
    if (__WantedTiming(card) == SDBusTimingDefault) {
        return SDStartSkip();
    }
    oserr = SDSetupSetBus(card, card->ClockHz, card->Width, timing, SDBusPowerOn);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    TRACE("SD: card and host use %s timing", SDCardTimingText(timing));
    return SDStartNoCommand();
}

/////////////////////////////////////////////////////////////////////////////
// Final clock and tuning.

// Data clock. No command. Raises the card clock from the setup rate to the
// data rate of the timing in use (__TimingClockHz), for example 25 MHz at
// default timing, 50 MHz at high speed or 208 MHz at SDR104, or to the lower
// limit of the setup options (SDSetupDataClockStart).
static SDStart_t
__DataClockStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    (void)request;
    return SDSetupDataClockStart(card, __TimingClockHz(card->Timing));
}

// CMD19 SEND_TUNING_BLOCK, sent as one tuning request (SDDataTuning in
// host.h). Runs only when the host lists the card's timing in
// SDHostLimits_t.TuningTimings (SDSetupTuningNeeded): SDR104 always, SDR50
// and DDR50 on hosts that say so. The host sends CMD19 as often as it needs,
// checks each 64-byte block on four lines itself and completes the request
// once. Tuning runs at the final clock, after the data clock step, as
// mmc_sd_init_uhs_card in Linux tunes after it has set the timing and clock.
// The request comes from SDCardPrepareTuning, which the sector layer uses
// for a new tuning too.
// - Success: the host samples at its tuned point (SDCardTuningTuned), and
//   setup ends with the card ready.
// - A failure at DDR50: WARNING, and setup ends with the card ready at
//   DDR50. Linux does the same in mmc_sd_init_uhs_card. Its comment says
//   that CMD19 at DDR50 came with version 3.01 of the specification, so
//   older cards may not answer it. The host samples at its untuned point,
//   and the card has no tuning result (SDCardTuningNone, from the data
//   clock step), so it is never tuned again while it runs.
// - A failure at any other timing: fail. The timing part began with CMD6
//   in check mode, so setup ends with SDCardSetupTimingFailed for this
//   timing.
// Only the status counts. The host does not deliver the responses of the
// tuning commands (host.h).
static SDStart_t
__TuningStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (!SDSetupTuningNeeded(card)) {
        return SDStartSkip();
    }

    SDCardPrepareTuning(card, request);
    return SDStartSubmit();
}

static SDVerdict_t
__TuningFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;

    if (result->Status == OS_EOK) {
        TRACE("SD: the host has tuned its sampling point for %s", SDCardTimingText(card->Timing));
        card->Tuning = SDCardTuningTuned;
        return SDVerdictNext();
    }
    if (card->Timing == SDBusTimingSdDdr50) {
        WARNING("SD: tuning at UHS DDR50 failed: %u, going on without tuning", result->Status);
        return SDVerdictNext();
    }
    return SDVerdictFail(result->Status);
}

/////////////////////////////////////////////////////////////////////////////
// The setup sequence, one row per step, in the order they run. Rows without
// a Finish function send no command. When a Start function fails with
// SDStartFail, no command reached the card, and setup reports
// SDCardSetupHostFailed. The two DAT0 checks instead end with
// SDStartCheckFailed when the card's line is at the wrong level, which
// counts against the part that runs, as a failed command does. The SDSetup*
// functions are shared with MMC setup (setup.h). CMD13 (SDSetupStatusFinish)
// confirms that the card is in the transfer state and ready for data. A
// failure there counts against the last feature that changed the bus
// (SDCardSetupPart).
//
// The five rows from CMD11 on run only after ACMD41 has gone on to them
// (__OperatingConditionFinish). Without the switch, ACMD41 goes on with CMD2.
// Tuning must stay the last row. Every SetBus call drops the tuning result
// (host.h), so no row with a SetBus call may come after it.

static const SDStep_t g_setupSteps[] = {
    [__StepPowerOff]           = { "power off",                __PowerOffStart,           NULL },
    [__StepPowerOn]            = { "power on",                 __PowerOnStart,            NULL },
    [__StepGoIdle]             = { "CMD0 GO_IDLE_STATE",       SDSetupGoIdleStart,        SDSetupGoIdleFinish },
    [__StepInterfaceCondition] = { "CMD8 SEND_IF_COND",        __InterfaceConditionStart, __InterfaceConditionFinish },
    [__StepAppCommand]         = { "CMD55 APP_CMD for ACMD41", __AppCommandStart,         __AppCommandFinish },
    [__StepOperatingCondition] = { "ACMD41 SD_SEND_OP_COND",   __OperatingConditionStart, __OperatingConditionFinish },
    [__StepVoltageSwitch]      = { "CMD11 VOLTAGE_SWITCH",     __VoltageSwitchStart,      __VoltageSwitchFinish },
    [__StepLinesLow]           = { "DAT0 low after CMD11",     __LinesLowStart,           NULL },
    [__StepHostSignal]         = { "host switch to 1.8 V",     __HostSignalStart,         NULL },
    [__StepSignalClock]        = { "clock at 1.8 V",           __SignalClockStart,        NULL },
    [__StepLinesHigh]          = { "DAT0 high at 1.8 V",       __LinesHighStart,          NULL },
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
    [__StepTuning]             = { "CMD19 SEND_TUNING_BLOCK",  __TuningStart,             __TuningFinish },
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
