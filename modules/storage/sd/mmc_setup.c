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
 * MMC and eMMC device setup.
 *
 * This setup continues the SD setup of sd_setup.c. The SD setup must have run
 * on this host just before and ended with SDCardSetupNoCard. It is the SD
 * setup that power cycled the device, waited for its supply and gave it its
 * first clock cycles, so this setup does not power cycle it again. Its first
 * step only puts the bus back to one data line, default timing and the setup
 * clock, whatever the SD attempt left behind. It sends CMD0 again, which
 * resets the device whatever the SD commands did to it, and goes on with
 * CMD1. Linux probes the same way: one power up, then SD, then MMC.
 *
 * Setup is one step table, g_setupSteps at the end of this file, run by the
 * step sequence runner (sequence.h), in the same way as the SD setup in
 * sd_setup.c. The table is the list of steps. Each row is one command or one
 * action, in the order of the "eMMC initialization" in
 * docs/sdhci-driver-design.md. Rows that SD setup has as well use the shared
 * step functions of setup.h. Every other row has a pair of small functions
 * above the table. The Start function fills in the command, and the Finish
 * function reads the device's answer and picks the next row. The comment
 * above each pair says what the command does, what the device answers and
 * where each answer leads.
 *
 * Why the rows come in this order:
 * - The EXT_CSD is read right after selection, on one data line at the setup
 *   clock. It holds the capacity of a sector addressed device, the timings
 *   the device supports and the busy times of CMD6, which every later switch
 *   needs.
 * - The user area and the write cache come next, because they change no bus
 *   setting.
 * - Eight or four data lines come before high speed. MMC has no register
 *   that says which lines are wired, so the EXT_CSD is read again on the new
 *   lines to check them.
 * - The clock is raised last, after CMD13 has shown that the device is ready
 *   with every change made.
 * - On every bus change the device switches first and the host follows,
 *   because the device changes its lines only after its busy signal.
 *
 * The bus width and high speed steps run only when the device, the host and
 * the setup options allow them. A failure there fails setup with a result
 * that names the feature (SDCardSetupBusWidthFailed or
 * SDCardSetupHighSpeedFailed), so the caller can set the device up again
 * without it.
 *
 * A CMD6 in MMC carries no data. The device answers R1b and holds DAT0 low
 * while it changes the EXT_CSD byte, and the host completes the request once
 * the device lets go. A device that cannot make the change keeps the old
 * value and sets SWITCH_ERROR in its card status, so every CMD6 is followed
 * by a CMD13. SWITCH_ERROR is in the MMC card error mask, so the host
 * reports it as a card error of that CMD13, and SDSetupStatusFinish fails
 * the step.
 *
 * Section numbers in parentheses refer to JEDEC JESD84-B51. The order of the
 * steps follows mmc_init_card in Linux drivers/mmc/core/mmc.c (v6.18).
 */

#include <ddk/utils.h>
#include "mmc_setup.h"
#include "setup.h"
#include <string.h>

// Longest wait for the 512 EXT_CSD bytes. The device starts sending within
// its read access time, at most 10 times TAAC plus NSAC clock cycles, which
// the CSD fields limit to 800 ms plus 25.5 ms at 1 MHz. The 512 bytes and
// their CRC take about 21 ms on one data line at 200 kHz. 1 s covers both
// with room for the worker.
#define __EXT_CSD_READ_TIMEOUT_US 1000000U

// Longest busy time of a CMD6, in milliseconds. A device names its own time
// in GENERIC_CMD6_TIME (EXT_CSD revision 6 and later). Without it, 500 ms is
// used, the default of Linux (DEFAULT_CMD6_TIMEOUT_MS). The value is kept
// between 100 ms, which leaves room for a worker that wakes late, and
// 2550 ms, the largest time the 8-bit field can name.
#define __SWITCH_DEFAULT_MS 500U
#define __SWITCH_MINIMUM_MS 100U
#define __SWITCH_MAXIMUM_MS 2550U
// A switch of PARTITION_CONFIG uses PARTITION_SWITCH_TIME when the device
// names it, and at least 300 ms, because some devices name too short a time
// (Linux MMC_MIN_PART_SWITCH_TIME).
#define __PARTITION_SWITCH_MINIMUM_MS 300U
// A switch of CACHE_CTRL waits at least 1600 ms. Linux found devices that
// need about 800 ms to turn the cache on after a power failure
// (MIN_CACHE_EN_TIMEOUT_MS), and turning it off may write the cache back.
#define __CACHE_SWITCH_MINIMUM_MS 1600U

// Relative address the host gives the device with CMD3. Any value but 0
// works, because 0 deselects every device. Linux uses 1 as well.
#define __RELATIVE_ADDRESS 0x0001U

// Rows of g_setupSteps, in table order. GoTo verdicts use these names.
enum __SetupStep {
    __StepBusSetup,
    __StepGoIdle,
    __StepOperatingCondition,
    __StepIdentify,
    __StepRelativeAddress,
    __StepCardData,
    __StepSelect,
    __StepBlockLength,
    __StepExtCsd,
    __StepPartitionSwitch,
    __StepPartitionStatus,
    __StepCacheSwitch,
    __StepCacheStatus,
    __StepBusWidthSwitch,
    __StepBusWidthStatus,
    __StepHostBusWidth,
    __StepExtCsdCheck,
    __StepHighSpeedSwitch,
    __StepHighSpeedStatus,
    __StepHostTiming,
    __StepStatus,
    __StepWriteProtect,
    __StepDataClock,
    __StepCount
};

/////////////////////////////////////////////////////////////////////////////
// Helpers shared by the steps.

// Busy timeout of a CMD6 in microseconds. Starts from the device's
// GENERIC_CMD6_TIME, or the default when it names none. deviceMs is a time
// the device names for this one field, such as PARTITION_SWITCH_TIME, or zero
// for none, and wins when it is longer. The result is raised to minimumMs and
// kept within the bounds described at __SWITCH_DEFAULT_MS.
static uint32_t
__SwitchTimeoutUs(
    _In_ const SDCard_t* card,
    _In_ uint32_t        deviceMs,
    _In_ uint32_t        minimumMs)
{
    uint32_t timeoutMs = card->MMCRegisters.ExtCsd.GenericSwitchTimeMs;

    if (timeoutMs == 0) {
        timeoutMs = __SWITCH_DEFAULT_MS;
    }
    if (deviceMs > timeoutMs) {
        timeoutMs = deviceMs;
    }
    if (timeoutMs < minimumMs) {
        timeoutMs = minimumMs;
    }
    if (timeoutMs < __SWITCH_MINIMUM_MS) {
        timeoutMs = __SWITCH_MINIMUM_MS;
    }
    if (timeoutMs > __SWITCH_MAXIMUM_MS) {
        timeoutMs = __SWITCH_MAXIMUM_MS;
    }
    return timeoutMs * 1000U;
}

// Fills in CMD6 SWITCH, which writes value into EXT_CSD byte index. The
// answer is R1b, and the busy timeout replaces the default of
// SDSetupPrepareCommand.
static void
__PrepareSwitch(
    _In_ SDCard_t*    card,
    _In_ SDRequest_t* request,
    _In_ uint8_t      index,
    _In_ uint8_t      value,
    _In_ uint32_t     timeoutUs)
{
    SDSetupPrepareCommand(card, request, MMC_CMD_SWITCH, MMCSwitchArgument(index, value), SDResponseR1b);
    request->DataTimeoutUs = timeoutUs;
}

// Starts CMD8 SEND_EXT_CSD, which puts the 512 EXT_CSD bytes in the first
// bytes of the host's control buffer. The answer is R1. Fails the step when
// the control buffer cannot be used.
static SDStart_t
__StartExtCsdRead(
    _In_ SDCard_t*    card,
    _In_ SDRequest_t* request)
{
    return SDSetupStartControlRead(
        card,
        request,
        MMC_CMD_SEND_EXT_CSD,
        0,
        MMC_EXT_CSD_SIZE,
        __EXT_CSD_READ_TIMEOUT_US
    );
}

/////////////////////////////////////////////////////////////////////////////
// Bus state.

// Bus setup. No command. The SD setup that ran just before on this host has
// power cycled the device and left it powered, so this setup does not power
// cycle it again. One SetBus call puts the bus in the state that setup needs
// whatever the SD attempt left behind: power on, the setup clock (400 kHz or
// less), one data line and default timing (SDSetupApplySetupBus). The device
// has had its power-up time and its 74 clock cycles during the SD attempt,
// so no delay follows. Fails when the host has no clock rate of 400 kHz or
// below, or cannot apply the settings.
static SDStart_t
__BusSetupStart(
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
    return SDStartNoCommand();
}

/////////////////////////////////////////////////////////////////////////////
// Power up.

// CMD1 SEND_OP_COND. Starts the device's power up and asks whether it has
// finished. The argument holds the supply voltages the host can provide and
// the sector access mode, which tells the device that the host can address
// sectors. The answer (R3) is the device's operating conditions register.
// - No answer to the first CMD1: the slot holds no MMC device either. End
//   with OS_ENOENT. This is the normal outcome for an empty slot.
// - READY clear: the device is still busy. Wait 10 ms and repeat CMD1
//   (SDSetupRetryOperatingCondition), for at most about one second.
// - READY set: the access mode says how the device is addressed, in sectors
//   (above 2 GiB) or in bytes. Go on. A reserved access mode fails.
// - Any other error, or no answer after an earlier answer: fail.
static SDStart_t
__OperatingConditionStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint32_t  voltages;

    voltages = card->Host->Limits.SupplyVoltages & MMC_OCR_VOLTAGE_MASK;
    if (voltages == 0) {
        return SDStartFail(OS_ENOTSUPPORTED);
    }
    SDSetupPrepareCommand(card, request, MMC_CMD_SEND_OP_COND, MMCOpCondArgument(voltages), SDResponseR3);
    return SDStartSubmit();
}

static SDVerdict_t
__OperatingConditionFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    uint32_t  ocr;

    if (SDResultNoAnswer(result) && !card->Setup.OperatingConditionAnswered) {
        return SDVerdictEnd(OS_ENOENT);
    }
    if (result->Status != OS_EOK) {
        return SDVerdictFail(result->Status);
    }

    card->Setup.OperatingConditionAnswered = true;
    ocr = result->Response[0];
    if ((ocr & MMC_OCR_READY) == 0) {
        return SDSetupRetryOperatingCondition(card, __StepOperatingCondition);
    }
    switch (ocr & MMC_OCR_ACCESS_MODE_MASK) {
        case MMC_OCR_ACCESS_MODE_SECTOR:
            card->Addressing = SDCardAddressingSectors;
            return SDVerdictNext();
        case MMC_OCR_ACCESS_MODE_BYTE:
            card->Addressing = SDCardAddressingBytes;
            return SDVerdictNext();
        default:
            WARNING("MMC: the device reports the reserved access mode in its OCR 0x%08x", ocr);
            return SDVerdictFail(OS_EPROTOCOL);
    }
}

/////////////////////////////////////////////////////////////////////////////
// Identification.

// CMD3 SET_RELATIVE_ADDR. The host gives the device its relative address
// (__RELATIVE_ADDRESS), unlike SD, where the card picks one. Later commands
// name the device by it. The answer is R1. Fails on any error or reported
// card error (SDSetupAcceptedFinish).
static SDStart_t
__RelativeAddressStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    card->RelativeAddress = __RELATIVE_ADDRESS;
    SDSetupPrepareCommand(
        card,
        request,
        MMC_CMD_SET_RELATIVE_ADDR,
        MMCRelativeAddressArgument(card->RelativeAddress),
        SDResponseR1
    );
    return SDStartSubmit();
}

// CMD9 SEND_CSD, started by SDSetupCardDataStart. The device sends its card
// specific data register (R2).
// - CSD_STRUCTURE 0 (version 1.0): the decoder rejects it. Fail.
// - SPEC_VERS below 4: the device follows a system specification older than
//   4.0. It has no EXT_CSD, no CMD6 SWITCH and only one data line. Not
//   supported (WARNING), fail.
// - A byte addressed device whose CSD gives no capacity: fail.
// - Otherwise go on. A byte addressed device takes its capacity from here.
static SDVerdict_t
__CardDataFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    if (result->Status != OS_EOK) {
        return SDVerdictFail(result->Status);
    }
    oserr = MMCCsdDecode(result->Response, &card->MMCRegisters.Csd);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }
    if (card->MMCRegisters.Csd.SpecVersion < MMC_CSD_SPEC_VERSION_4) {
        WARNING("MMC: the device follows system specification version %u, which has no EXT_CSD, not supported",
                card->MMCRegisters.Csd.SpecVersion);
        return SDVerdictFail(OS_ENOTSUPPORTED);
    }
    if (card->Addressing == SDCardAddressingBytes) {
        if (card->MMCRegisters.Csd.SectorCount == 0) {
            WARNING("MMC: the CSD of the byte addressed device gives no capacity (READ_BL_LEN %u)",
                    card->MMCRegisters.Csd.ReadBlockLengthLog2);
            return SDVerdictFail(OS_EPROTOCOL);
        }
        card->SectorCount = card->MMCRegisters.Csd.SectorCount;
    }
    return SDVerdictNext();
}

/////////////////////////////////////////////////////////////////////////////
// EXT_CSD.

// Takes the capacity of a sector addressed device from SEC_COUNT. The field
// exists from EXT_CSD revision 2 on, and every sector addressed device must
// fill it in. A byte addressed device has its capacity from the CSD already.
static oserr_t
__TakeExtCsdCapacity(
    _In_ SDCard_t* card)
{
    const MMCExtCsd_t* extCsd = &card->MMCRegisters.ExtCsd;

    if (card->Addressing != SDCardAddressingSectors) {
        return OS_EOK;
    }
    if (extCsd->Revision < MMC_EXT_CSD_REVISION_SEC_COUNT || extCsd->SectorCount == 0) {
        WARNING("MMC: the sector addressed device gives no capacity (EXT_CSD revision %u, SEC_COUNT %u)",
                extCsd->Revision, extCsd->SectorCount);
        return OS_EPROTOCOL;
    }
    card->SectorCount = extCsd->SectorCount;
    return OS_EOK;
}

// CMD8 SEND_EXT_CSD. The device sends its 512-byte EXT_CSD as a data read on
// one line. The bytes arrive in the host's control buffer and are decoded
// only after the read has completed and a memory barrier
// (SDSetupControlData). A copy is kept for the check after the switch to
// more data lines.
// - CSD_STRUCTURE [194] above 2: a layout the decoder does not know. Fail.
// - A sector addressed device without SEC_COUNT: fail.
// - Any other error: fail.
static SDStart_t
__ExtCsdStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    return __StartExtCsdRead(context, request);
}

static SDVerdict_t
__ExtCsdFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }

    memcpy(card->Setup.MMCFirstExtCsd, SDSetupControlData(card), MMC_EXT_CSD_SIZE);
    oserr = MMCExtCsdDecode(card->Setup.MMCFirstExtCsd, &card->MMCRegisters.ExtCsd);
    if (oserr != OS_EOK) {
        WARNING("MMC: the EXT_CSD layout (CSD_STRUCTURE) is not supported: %u", oserr);
        return SDVerdictFail(oserr);
    }
    MMCCidYearForRevision(&card->MMCRegisters.Cid, card->MMCRegisters.ExtCsd.Revision);

    oserr = __TakeExtCsdCapacity(card);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }
    TRACE("MMC: EXT_CSD revision %u, device type 0x%02x, partition config 0x%02x, cache control %u, "
          "CMD6 time %u ms",
          card->MMCRegisters.ExtCsd.Revision, card->MMCRegisters.ExtCsd.DeviceType,
          card->MMCRegisters.ExtCsd.PartitionConfig, card->MMCRegisters.ExtCsd.CacheControl,
          card->MMCRegisters.ExtCsd.GenericSwitchTimeMs);
    return SDVerdictNext();
}

/////////////////////////////////////////////////////////////////////////////
// User area and write cache.

// Whether PARTITION_ACCESS selects another partition than the user area,
// such as a boot partition. The field is reset by CMD0 (it is R/W/E_P), so
// this is rare, but nothing else here reads or writes those partitions.
static bool
__PartitionSwitchNeeded(
    _In_ const SDCard_t* card)
{
    return (card->MMCRegisters.ExtCsd.PartitionConfig & MMC_PARTITION_ACCESS_MASK) != 0;
}

// CMD6 SWITCH of PARTITION_CONFIG. Only when PARTITION_ACCESS is not zero.
// Writes the byte back with PARTITION_ACCESS zero, so data commands reach
// the user area. The boot settings in the other bits stay as they are. The
// busy timeout uses PARTITION_SWITCH_TIME. Fails on any error.
static SDStart_t
__PartitionSwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint8_t   value;

    if (!__PartitionSwitchNeeded(card)) {
        return SDStartSkip();
    }
    value = (uint8_t)(card->MMCRegisters.ExtCsd.PartitionConfig & ~MMC_PARTITION_ACCESS_MASK);
    NOTICE("MMC: partition access %u selected, switching to the user area",
           card->MMCRegisters.ExtCsd.PartitionConfig & MMC_PARTITION_ACCESS_MASK);
    __PrepareSwitch(
        card,
        request,
        MMC_EXT_CSD_PARTITION_CONFIG,
        value,
        __SwitchTimeoutUs(card, card->MMCRegisters.ExtCsd.PartitionSwitchTimeMs, __PARTITION_SWITCH_MINIMUM_MS)
    );
    return SDStartSubmit();
}

// CMD13 SEND_STATUS after the switch of PARTITION_CONFIG. The host has waited
// for the device to let go of DAT0, so the device must be back in the
// transfer state without SWITCH_ERROR (SDSetupStatusFinish). Fails
// otherwise. On success the decoded field follows the device.
static SDStart_t
__PartitionStatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (!__PartitionSwitchNeeded(card)) {
        return SDStartSkip();
    }
    SDCardPrepareStatus(card, request);
    return SDStartSubmit();
}

static SDVerdict_t
__PartitionStatusFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t*   card = context;
    SDVerdict_t verdict;

    verdict = SDSetupStatusFinish(card, result);
    if (verdict.Kind == SDVerdictKindNext) {
        card->MMCRegisters.ExtCsd.PartitionConfig &= (uint8_t)~MMC_PARTITION_ACCESS_MASK;
    }
    return verdict;
}

// Whether the write cache is on. The storage contract has no flush request,
// so data in the cache could be lost on power loss without the client ever
// knowing. CACHE_CTRL is reset by CMD0 (it is R/W/E_P), so this is rare.
static bool
__CacheSwitchNeeded(
    _In_ const SDCard_t* card)
{
    return (card->MMCRegisters.ExtCsd.CacheControl & MMC_CACHE_CTRL_ON) != 0;
}

// CMD6 SWITCH of CACHE_CTRL to zero. Only when the cache is on. The device
// writes the cache back before it lets go of DAT0, so the busy timeout is at
// least 1.6 s. Fails on any error.
static SDStart_t
__CacheSwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (!__CacheSwitchNeeded(card)) {
        return SDStartSkip();
    }
    NOTICE("MMC: the write cache is on, turning it off");
    __PrepareSwitch(card, request, MMC_EXT_CSD_CACHE_CTRL, 0, __SwitchTimeoutUs(card, 0, __CACHE_SWITCH_MINIMUM_MS));
    return SDStartSubmit();
}

// CMD13 SEND_STATUS after the switch of CACHE_CTRL, as for the partition.
static SDStart_t
__CacheStatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (!__CacheSwitchNeeded(card)) {
        return SDStartSkip();
    }
    SDCardPrepareStatus(card, request);
    return SDStartSubmit();
}

static SDVerdict_t
__CacheStatusFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t*   card = context;
    SDVerdict_t verdict;

    verdict = SDSetupStatusFinish(card, result);
    if (verdict.Kind == SDVerdictKindNext) {
        card->MMCRegisters.ExtCsd.CacheControl &= (uint8_t)~MMC_CACHE_CTRL_ON;
    }
    return verdict;
}

/////////////////////////////////////////////////////////////////////////////
// Eight or four data lines.

// Number of data lines setup switches to. Eight when the slot is wired for
// them and the options set no limit, four when the slot is wired for four
// and the options allow four, one otherwise. Every device of system
// specification 4.0 and later supports all three, so the host decides.
static enum SDBusWidth
__WideBusWidth(
    _In_ const SDCard_t* card)
{
    uint32_t              widths = card->Host->Limits.BusWidths;
    enum SDCardWidthLimit limit = card->Setup.Options.WidthLimit;

    if ((widths & SD_HOST_BUS_WIDTH_8) != 0 && limit == SDCardWidthLimitNone) {
        return SDBusWidth8;
    }
    if ((widths & SD_HOST_BUS_WIDTH_4) != 0 && limit != SDCardWidthLimitOneLine) {
        return SDBusWidth4;
    }
    return SDBusWidth1;
}

// CMD6 SWITCH of BUS_WIDTH to eight or four lines. Skipped when the device
// stays at one line (__WideBusWidth). From here on, a failed command fails
// setup with SDCardSetupBusWidthFailed. The device switches first and the
// host follows after the CMD13, because the device changes its lines only
// after the busy signal. Fails on any error.
static SDStart_t
__BusWidthSwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t*       card = context;
    enum SDBusWidth width = __WideBusWidth(card);

    if (width == SDBusWidth1) {
        return SDStartSkip();
    }
    card->Setup.Part = SDCardSetupPartBusWidth;
    __PrepareSwitch(
        card,
        request,
        MMC_EXT_CSD_BUS_WIDTH,
        width == SDBusWidth8 ? MMC_BUS_WIDTH_8 : MMC_BUS_WIDTH_4,
        __SwitchTimeoutUs(card, 0, 0)
    );
    return SDStartSubmit();
}

// CMD13 SEND_STATUS after the switch of BUS_WIDTH. The answer comes on the
// CMD line, so the width does not matter yet. SWITCH_ERROR or another state
// than transfer fails setup (SDSetupStatusFinish).
static SDStart_t
__BusWidthStatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (__WideBusWidth(card) == SDBusWidth1) {
        return SDStartSkip();
    }
    SDCardPrepareStatus(card, request);
    return SDStartSubmit();
}

// Host bus width. No command. Switches the host to the new width at the
// setup clock, with default timing. The device has already switched, so a
// failure leaves device and host at different widths. Setup then fails as a
// host failure, and the device must be set up again from power off (SetBus
// in host.h).
static SDStart_t
__HostBusWidthStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t*       card = context;
    enum SDBusWidth width = __WideBusWidth(card);
    oserr_t         oserr;

    (void)request;
    if (width == SDBusWidth1) {
        return SDStartSkip();
    }
    oserr = SDSetupSetBus(card, card->ClockHz, width, SDBusTimingDefault, SDBusPowerOn);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    return SDStartNoCommand();
}

// CMD8 SEND_EXT_CSD again, now on the new data lines. MMC has no register
// that lists the widths a device was wired for, so this read is the check.
// A line that is not wired, or wired badly, gives a data CRC error or bytes
// that differ from the first copy.
// - The read only fields equal the first copy: go on with high speed.
// - A difference (WARNING) or any error: fail.
static SDStart_t
__ExtCsdCheckStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (card->Width == SDBusWidth1) {
        return SDStartSkip();
    }
    return __StartExtCsdRead(card, request);
}

static SDVerdict_t
__ExtCsdCheckFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        return SDVerdictFail(oserr);
    }
    if (!MMCExtCsdSameProperties(card->Setup.MMCFirstExtCsd, SDSetupControlData(card))) {
        WARNING("MMC: the EXT_CSD read on %s differs from the one read on one data line",
                SDCardDataLinesText(card->Width));
        return SDVerdictFail(OS_EPROTOCOL);
    }
    TRACE("MMC: device and host use %s", SDCardDataLinesText(card->Width));
    return SDVerdictNext();
}

/////////////////////////////////////////////////////////////////////////////
// High speed.

// Whether setup may switch to high speed: DEVICE_TYPE lists high speed at 26
// or 52 MHz, the host supports high speed, and the setup options do not
// limit the timing.
static bool
__HighSpeedAllowed(
    _In_ const SDCard_t* card)
{
    return (card->MMCRegisters.ExtCsd.DeviceType & (MMC_DEVICE_TYPE_HS_26 | MMC_DEVICE_TYPE_HS_52)) != 0 &&
           (card->Host->Limits.Flags & SD_HOST_FLAG_HIGH_SPEED) != 0 &&
           card->Setup.Options.TimingLimit == SDCardTimingLimitNone;
}

// CMD6 SWITCH of HS_TIMING to high speed. Runs only when high speed is
// allowed (__HighSpeedAllowed). Otherwise this step and the other high speed
// steps are skipped. From here on, a failed command fails setup with
// SDCardSetupHighSpeedFailed. Fails on any error.
static SDStart_t
__HighSpeedSwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (!__HighSpeedAllowed(card)) {
        return SDStartSkip();
    }
    card->Setup.Part = SDCardSetupPartHighSpeed;
    __PrepareSwitch(card, request, MMC_EXT_CSD_HS_TIMING, MMC_HS_TIMING_HIGH_SPEED, __SwitchTimeoutUs(card, 0, 0));
    return SDStartSubmit();
}

// CMD13 SEND_STATUS after the switch of HS_TIMING, still at the setup clock,
// where both timings work. SWITCH_ERROR or another state than transfer fails
// setup (SDSetupStatusFinish).
static SDStart_t
__HighSpeedStatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (!__HighSpeedAllowed(card)) {
        return SDStartSkip();
    }
    SDCardPrepareStatus(card, request);
    return SDStartSubmit();
}

// Host timing. No command. Switches the host to high-speed timing, still at
// the setup clock and with the current bus width. The clock is raised only
// in the last step, after CMD13. The device has already switched, so a
// failure leaves device and host at different timings. Setup then fails as
// a host failure, and the device must be set up again from power off.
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
    TRACE("MMC: device and host use high-speed timing");
    return SDStartNoCommand();
}

/////////////////////////////////////////////////////////////////////////////
// Final clock.

// Data clock. No command. Raises the clock from the setup rate to the data
// rate (SDSetupDataClockStart). At default timing the standard allows
// 26 MHz. At high speed it is 52 MHz when DEVICE_TYPE lists HS_52, and
// 26 MHz for a device that lists only HS_26.
static SDStart_t
__DataClockStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint32_t  timingClockHz = SD_CARD_MMC_DEFAULT_SPEED_CLOCK_HZ;

    (void)request;
    if (card->Timing == SDBusTimingHighSpeed && (card->MMCRegisters.ExtCsd.DeviceType & MMC_DEVICE_TYPE_HS_52) != 0) {
        timingClockHz = SD_CARD_MMC_HIGH_SPEED_CLOCK_HZ;
    }
    return SDSetupDataClockStart(card, timingClockHz);
}

/////////////////////////////////////////////////////////////////////////////
// The setup sequence, one row per step, in the order they run. Rows without
// a Finish function send no command. When a Start function fails, no command
// reached the device, and setup reports SDCardSetupHostFailed. The SDSetup*
// functions are shared with SD setup (setup.h). The last CMD13
// (SDSetupStatusFinish) confirms that the device is in the transfer state
// and ready for data. A failure there counts against the last feature that
// changed the bus (SDCardSetupPart).

static const SDStep_t g_setupSteps[] = {
    [__StepBusSetup]           = { "bus setup",                          __BusSetupStart,           NULL },
    [__StepGoIdle]             = { "CMD0 GO_IDLE_STATE",                 SDSetupGoIdleStart,        SDSetupGoIdleFinish },
    [__StepOperatingCondition] = { "CMD1 SEND_OP_COND",                  __OperatingConditionStart, __OperatingConditionFinish },
    [__StepIdentify]           = { "CMD2 ALL_SEND_CID",                  SDSetupIdentifyStart,      SDSetupIdentifyFinish },
    [__StepRelativeAddress]    = { "CMD3 SET_RELATIVE_ADDR",             __RelativeAddressStart,    SDSetupAcceptedFinish },
    [__StepCardData]           = { "CMD9 SEND_CSD",                      SDSetupCardDataStart,      __CardDataFinish },
    [__StepSelect]             = { "CMD7 SELECT_CARD",                   SDSetupSelectStart,        SDSetupAcceptedFinish },
    [__StepBlockLength]        = { "CMD16 SET_BLOCKLEN",                 SDSetupBlockLengthStart,   SDSetupAcceptedFinish },
    [__StepExtCsd]             = { "CMD8 SEND_EXT_CSD",                  __ExtCsdStart,             __ExtCsdFinish },
    [__StepPartitionSwitch]    = { "CMD6 SWITCH PARTITION_CONFIG",       __PartitionSwitchStart,    SDSetupAcceptedFinish },
    [__StepPartitionStatus]    = { "CMD13 after PARTITION_CONFIG",       __PartitionStatusStart,    __PartitionStatusFinish },
    [__StepCacheSwitch]        = { "CMD6 SWITCH CACHE_CTRL",             __CacheSwitchStart,        SDSetupAcceptedFinish },
    [__StepCacheStatus]        = { "CMD13 after CACHE_CTRL",             __CacheStatusStart,        __CacheStatusFinish },
    [__StepBusWidthSwitch]     = { "CMD6 SWITCH BUS_WIDTH",              __BusWidthSwitchStart,     SDSetupAcceptedFinish },
    [__StepBusWidthStatus]     = { "CMD13 after BUS_WIDTH",              __BusWidthStatusStart,     SDSetupStatusFinish },
    [__StepHostBusWidth]       = { "host bus width",                     __HostBusWidthStart,       NULL },
    [__StepExtCsdCheck]        = { "CMD8 SEND_EXT_CSD on the new width", __ExtCsdCheckStart,        __ExtCsdCheckFinish },
    [__StepHighSpeedSwitch]    = { "CMD6 SWITCH HS_TIMING",              __HighSpeedSwitchStart,    SDSetupAcceptedFinish },
    [__StepHighSpeedStatus]    = { "CMD13 after HS_TIMING",              __HighSpeedStatusStart,    SDSetupStatusFinish },
    [__StepHostTiming]         = { "host timing",                        __HostTimingStart,         NULL },
    [__StepStatus]             = { "CMD13 SEND_STATUS",                  SDSetupStatusStart,        SDSetupStatusFinish },
    [__StepWriteProtect]       = { "write protect",                      SDSetupWriteProtectStart,  NULL },
    [__StepDataClock]          = { "data clock",                         __DataClockStart,          NULL },
};

// The rows are placed by their enum value, so the table and the enum cannot
// disagree about order. See the same check in sd_setup.c.
_Static_assert(sizeof(g_setupSteps) / sizeof(g_setupSteps[0]) == __StepCount,
               "g_setupSteps needs exactly one row per __SetupStep value");

/////////////////////////////////////////////////////////////////////////////
// Setup entry point.

oserr_t
MMCSetupWithOptions(
    _In_ SDCard_t*                   card,
    _In_ SDHost_t*                   host,
    _In_ const SDCardSetupOptions_t* options,
    _In_ SDCardSetupDoneFn           done,
    _In_ void*                       context)
{
    if (card == NULL) {
        return OS_EINVALPARAMS;
    }

    // The SD setup power cycled the device, and only its "no card" answer
    // shows that the slot holds no SD card, which must never see an MMC
    // command. The card still says so here: SDSetupBegin clears it below. A
    // setup that still runs is refused with OS_EBUSY by SDSetupBegin.
    if (card->State != SDCardStateSettingUp &&
        (card->State != SDCardStateNoCard || card->Kind != SDCardKindSd)) {
        ERROR("MMC: setup refused, it must follow an SD setup that found no SD card (state %u, kind %u)",
              (unsigned int)card->State, (unsigned int)card->Kind);
        return OS_EINVALPARAMS;
    }
    return SDSetupBegin(
        card,
        host,
        options,
        done,
        context,
        SDCardKindMmc,
        g_setupSteps,
        __StepCount
    );
}
