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
 * - Eight or four data lines come before the timing. MMC has no register
 *   that says which lines are wired, so the EXT_CSD is read again on the new
 *   lines to check them. HS200 needs four or eight lines and HS400 with
 *   enhanced strobe needs eight, so the choice of timing depends on the
 *   outcome (mmc_select_hs200 and mmc_select_hs400es in Linux also set the
 *   width first).
 * - One timing is chosen (__TargetTiming): HS400 with enhanced strobe,
 *   HS200, high speed or default. Only the rows of that timing run, the
 *   others are skipped. Each timing has rows of its own, also where HS400
 *   with enhanced strobe sends the same CMD6 as the high speed rows. On its
 *   way to HS400 the host follows the device to high speed before the
 *   CMD13, and at a faster clock, while the high speed rows check the
 *   device first. With shared rows the order would differ by timing. With
 *   rows of their own, the rows of one timing read top to bottom.
 * - At HS400 with enhanced strobe the device goes to high speed and the
 *   host follows at the high speed clock. CMD13 checks the device. Then the
 *   device switches its eight lines to dual data rate with enhanced strobe,
 *   and CMD13 checks it again. Then the device switches to HS400, the host
 *   follows with HS400 timing and samples with the device's strobe, and a
 *   last CMD13 checks it. This is the order of mmc_select_hs400es. Every
 *   one of these CMD13 must succeed, because no tuning is pending.
 * - At HS200 the host follows the device to HS200 timing at the high speed
 *   clock, and CMD13 runs there, as in mmc_select_hs200. Before tuning, a
 *   CRC error of that CMD13 is let pass, and it is the only CMD13 at HS200.
 * - The clock is raised to the data rate after CMD13 has shown that the
 *   device is ready with every change made.
 * - Tuning comes last, at HS200 only. It needs the final clock, and every
 *   SetBus call drops its result (host.h), so no SetBus call may follow it.
 *   HS400 with enhanced strobe needs no tuning.
 * - On every bus change the device switches first and the host follows,
 *   because the device changes its lines only after its busy signal.
 *
 * The bus width and timing steps run only when the device, the host and the
 * setup options allow them. A failure there fails setup with a result that
 * names the feature (SDCardSetupBusWidthFailed or SDCardSetupTimingFailed),
 * so the caller can set the device up again without it. A failed part of
 * HS400 with enhanced strobe therefore leads to a setup at HS200, and a
 * failed HS200 part to a setup at high speed.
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

// Longest time the whole tuning at HS200 may take. An SDHCI host that
// follows Linux sends at most 40 tuning commands (MAX_TUNING_LOOP in
// drivers/mmc/host/sdhci.c) and waits up to 50 ms for each tuning block
// (sdhci_send_tuning). 40 times 50 ms is 2 s. A tuning that works takes far
// less, because each block arrives within microseconds.
#define __TUNING_COMMANDS_MAXIMUM 40U
#define __TUNING_BLOCK_WAIT_US    50000U
#define __TUNING_TIMEOUT_US       (__TUNING_COMMANDS_MAXIMUM * __TUNING_BLOCK_WAIT_US)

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
    __StepHs400EsHighSpeed,
    __StepHs400EsHighSpeedHost,
    __StepHs400EsHighSpeedStatus,
    __StepHs400EsBusWidth,
    __StepHs400EsBusWidthStatus,
    __StepHs400EsSwitch,
    __StepHs400EsHostTiming,
    __StepHs400EsStatus,
    __StepHs200Switch,
    __StepHs200HostTiming,
    __StepHs200Status,
    __StepHighSpeedSwitch,
    __StepHighSpeedStatus,
    __StepHighSpeedHostTiming,
    __StepStatus,
    __StepWriteProtect,
    __StepDataClock,
    __StepTuning,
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

// Highest clock of a timing on this device. Default timing allows 26 MHz.
// High speed allows 52 MHz when DEVICE_TYPE lists HS_52, and 26 MHz for a
// device that lists only HS_26. HS200 and HS400 with enhanced strobe allow
// 200 MHz.
static uint32_t
__TimingClockHz(
    _In_ const SDCard_t*  card,
    _In_ enum SDBusTiming timing)
{
    switch (timing) {
        case SDBusTimingMmcHs400Es:
            return SD_CARD_MMC_HS400_ES_CLOCK_HZ;
        case SDBusTimingMmcHs200:
            return SD_CARD_MMC_HS200_CLOCK_HZ;
        case SDBusTimingHighSpeed:
            if ((card->MMCRegisters.ExtCsd.DeviceType & MMC_DEVICE_TYPE_HS_52) != 0) {
                return SD_CARD_MMC_HIGH_SPEED_CLOCK_HZ;
            }
            return SD_CARD_MMC_DEFAULT_SPEED_CLOCK_HZ;
        default:
            return SD_CARD_MMC_DEFAULT_SPEED_CLOCK_HZ;
    }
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

// Whether the write cache is on. Setup turns it off, so a write is stored
// once the device has programmed it, and the storage adapter answers a
// flush request without a command (SDStorageFlush). Turning the cache on
// would need a FLUSH_CACHE switch for each flush instead. CACHE_CTRL is reset
// by CMD0 (it is R/W/E_P), so finding it on is rare.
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
// - The read only fields equal the first copy: go on with the timing.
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
// Timing choice.

// Whether setup may switch to HS400 with enhanced strobe. The host lists it
// and the setup options do not block it (SDSetupTimingAllowed), DEVICE_TYPE
// lists HS400 at 1.8 V, and STROBE_SUPPORT is nonzero. Linux asks for the
// same in mmc_select_card_type. The bus must also be in the state the timing
// needs, because no later step changes it:
// - Eight data lines after the width part. HS400 has no four-line or
//   one-line mode, and mmc_select_hs400es in Linux gives up when the width
//   part ends below eight lines.
// - Lines that signal at 1.8 V (SDCard_t.Signal), for the reason given at
//   __Hs200Allowed below.
static bool
__Hs400EsAllowed(
    _In_ const SDCard_t* card)
{
    const MMCExtCsd_t* extCsd = &card->MMCRegisters.ExtCsd;

    if (!SDSetupTimingAllowed(card, SDBusTimingMmcHs400Es)) {
        return false;
    }
    if ((extCsd->DeviceType & MMC_DEVICE_TYPE_HS400_1_8V) == 0) {
        return false;
    }
    if (extCsd->StrobeSupport == 0) {
        return false;
    }
    if (card->Width != SDBusWidth8) {
        return false;
    }
    return card->Signal == SDBusSignal180;
}

// Whether setup may switch to HS200. The host lists it and the setup options
// do not block it (SDSetupTimingAllowed), and DEVICE_TYPE lists HS200 at
// 1.8 V. The bus must also be in the state HS200 needs, because no later
// step changes it:
// - Four or eight data lines after the width part. HS200 has no one-line
//   mode.
// - Lines that signal at 1.8 V (SDCard_t.Signal). Setup has no voltage
//   switch, so this holds only on a host that lists 1.8 V alone. A host that
//   lists both voltages starts at 3.3 V and stays below HS200. In a later
//   design such a host would switch the lines to 1.8 V at this point, as
//   mmc_select_hs200 in Linux does before its CMD6.
static bool
__Hs200Allowed(
    _In_ const SDCard_t* card)
{
    if (!SDSetupTimingAllowed(card, SDBusTimingMmcHs200)) {
        return false;
    }
    if ((card->MMCRegisters.ExtCsd.DeviceType & MMC_DEVICE_TYPE_HS200_1_8V) == 0) {
        return false;
    }
    if (card->Width != SDBusWidth4 && card->Width != SDBusWidth8) {
        return false;
    }
    return card->Signal == SDBusSignal180;
}

// Whether setup may switch to high speed: the host lists it and the setup
// options do not block it (SDSetupTimingAllowed), and DEVICE_TYPE lists high
// speed at 26 or 52 MHz.
static bool
__HighSpeedAllowed(
    _In_ const SDCard_t* card)
{
    return SDSetupTimingAllowed(card, SDBusTimingHighSpeed) &&
           (card->MMCRegisters.ExtCsd.DeviceType & (MMC_DEVICE_TYPE_HS_26 | MMC_DEVICE_TYPE_HS_52)) != 0;
}

// Timing that setup switches the device to. The timings are checked from
// the fastest down, and the first one allowed wins: HS400 with enhanced
// strobe, then HS200, then high speed, then default timing, which needs no
// switch. Each row of a timing switch runs only when its timing is the one
// returned here, so a later timing such as plain HS400 or DDR52 is one more
// check in this function. The answer stays the same while those rows run,
// because the width and the signaling voltage are settled before the first
// of them, and no row of a timing changes them.
static enum SDBusTiming
__TargetTiming(
    _In_ const SDCard_t* card)
{
    if (__Hs400EsAllowed(card)) {
        return SDBusTimingMmcHs400Es;
    }
    if (__Hs200Allowed(card)) {
        return SDBusTimingMmcHs200;
    }
    if (__HighSpeedAllowed(card)) {
        return SDBusTimingHighSpeed;
    }
    return SDBusTimingDefault;
}

/////////////////////////////////////////////////////////////////////////////
// HS400 with enhanced strobe.
//
// The rows follow mmc_select_hs400es in Linux, which also runs the width
// part first and needs it to end at eight lines (__Hs400EsAllowed). There
// are three switches, and the host follows the device after each of the
// two that change the timing:
// 1. CMD6 of HS_TIMING to high speed. The host follows with high speed
//    timing at the high speed clock, and CMD13 checks the device.
// 2. CMD6 of BUS_WIDTH to eight lines at dual data rate with enhanced
//    strobe, and CMD13 checks the device.
// 3. CMD6 of HS_TIMING to HS400. The host follows with HS400 timing, which
//    also turns on its strobe sampling, and CMD13 checks the device.
// The clock goes to 200 MHz in the data clock row, as mmc_select_timing
// raises it with mmc_set_bus_speed. No tuning follows, and no command after
// the last CMD13 (__FinalStatusStart).
//
// Every CMD13 here is strict. Linux checks each with
// mmc_switch_status(card, true), which fails on a CRC error. The HS200 part
// lets a CRC error pass because its host is not tuned yet at that point.
// Here the host samples responses at its fixed point at high speed, and with
// the device's strobe at HS400, so nothing waits to fix a CRC error, and it
// fails the part like any other error.

// CMD6 SWITCH of HS_TIMING to high speed, the first switch on the way to
// HS400 with enhanced strobe. Runs only when that timing is the target
// timing (__TargetTiming). Otherwise this step and the other HS400 steps are
// skipped. From here on, a failed command fails setup with
// SDCardSetupTimingFailed for HS400 with enhanced strobe. The slot then
// blocks that timing, and the next setup uses the fastest timing left, which
// is HS200 on a host that lists it. The busy timeout is GENERIC_CMD6_TIME,
// as in Linux. Fails on any error.
static SDStart_t
__Hs400EsHighSpeedSwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (__TargetTiming(card) != SDBusTimingMmcHs400Es) {
        return SDStartSkip();
    }
    SDSetupBeginTimingPart(card, SDBusTimingMmcHs400Es);
    __PrepareSwitch(card, request, MMC_EXT_CSD_HS_TIMING, MMC_HS_TIMING_HIGH_SPEED, __SwitchTimeoutUs(card, 0, 0));
    return SDStartSubmit();
}

// Host high speed timing on the way to HS400. No command. The device has
// switched, so the host follows with high speed timing and raises the clock
// to the high speed rate (__TimingClockHz), within the limits of
// SDSetupDataClockLimit. Linux does the same before its CMD13, because some
// devices do not answer CMD13 reliably at the setup clock. A failure leaves
// device and host at different timings. Setup then fails as a host failure,
// and the device must be set up again from power off.
static SDStart_t
__Hs400EsHighSpeedHostStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint32_t  clockHz;
    oserr_t   oserr;
    (void)request;

    if (__TargetTiming(card) != SDBusTimingMmcHs400Es) {
        return SDStartSkip();
    }

    clockHz = SDSetupDataClockLimit(
        card,
        __TimingClockHz(card, SDBusTimingHighSpeed)
    );
    oserr = SDSetupSetBus(
        card,
        clockHz,
        card->Width,
        SDBusTimingHighSpeed,
        SDBusPowerOn
    );
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }

    TRACE("MMC: device and host use high-speed timing at %u Hz on the way to HS400", card->ClockHz);
    return SDStartNoCommand();
}

// CMD13 SEND_STATUS in the HS400 part. Three rows use it, one after each
// CMD6 of the part. The device must be back in the transfer state without
// SWITCH_ERROR (SDSetupStatusFinish). A timeout, a CRC error or any other
// error fails the part, as described above. The third CMD13 runs at HS400
// timing and is the last command of setup at this timing.
static SDStart_t
__Hs400EsStatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (__TargetTiming(card) != SDBusTimingMmcHs400Es) {
        return SDStartSkip();
    }
    SDCardPrepareStatus(card, request);
    return SDStartSubmit();
}

// CMD6 SWITCH of BUS_WIDTH to eight lines at dual data rate with enhanced
// strobe (MMC_BUS_WIDTH_8_DDR with MMC_BUS_WIDTH_STROBE, 0x86). From now on
// the device moves data on both clock edges. CMD13 has no data, and the
// device still sends responses on one edge at high speed timing, so the
// CMD13 after this switch works with the host as it is. The host changes
// nothing here, as in Linux. Fails on any error.
static SDStart_t
__Hs400EsBusWidthSwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (__TargetTiming(card) != SDBusTimingMmcHs400Es) {
        return SDStartSkip();
    }

    __PrepareSwitch(
        card,
        request,
        MMC_EXT_CSD_BUS_WIDTH,
        MMC_BUS_WIDTH_8_DDR | MMC_BUS_WIDTH_STROBE,
        __SwitchTimeoutUs(card, 0, 0)
    );
    return SDStartSubmit();
}

// CMD6 SWITCH of HS_TIMING to HS400, with driver strength 0 in the upper
// bits (MMC_HS_TIMING_DRIVER_SHIFT), as for HS200. Linux picks the driver
// strength in mmc_select_driver_type, which gives 0 when neither host nor
// board names another type. No CMD13 follows at once: the device now
// answers at HS400 timing, so the host follows first, and the CMD13 after
// that checks both. Linux orders it the same way. Fails on any error.
static SDStart_t
__Hs400EsSwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint8_t   value;

    if (__TargetTiming(card) != SDBusTimingMmcHs400Es) {
        return SDStartSkip();
    }

    value = (uint8_t)(MMC_HS_TIMING_HS400 | (MMC_DRIVER_STRENGTH_DEFAULT << MMC_HS_TIMING_DRIVER_SHIFT));
    __PrepareSwitch(
        card,
        request,
        MMC_EXT_CSD_HS_TIMING,
        value,
        __SwitchTimeoutUs(card, 0, 0)
    );
    return SDStartSubmit();
}

// Host HS400 timing with enhanced strobe. No command. The device has
// switched, so the host follows with SDBusTimingMmcHs400Es on eight lines.
// The same SetBus call turns on the host's sampling with the device's
// strobe (host.h). Linux does this in two steps, mmc_set_timing and the
// host's hs400_enhanced_strobe hook. The clock stays at the high speed rate
// of the earlier host row, and the full 200 MHz comes in the data clock row.
// A failure leaves device and host at different timings. Setup then fails
// as a host failure, and the device must be set up again from power off.
static SDStart_t
__Hs400EsHostTimingStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    (void)request;
    if (__TargetTiming(card) != SDBusTimingMmcHs400Es) {
        return SDStartSkip();
    }

    oserr = SDSetupSetBus(
        card,
        card->ClockHz,
        card->Width,
        SDBusTimingMmcHs400Es,
        SDBusPowerOn
    );
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }

    TRACE("MMC: device and host use HS400 timing with enhanced strobe at %u Hz", card->ClockHz);
    return SDStartNoCommand();
}

/////////////////////////////////////////////////////////////////////////////
// HS200.
//
// The rows follow mmc_select_hs200 in Linux, which also runs the width part
// first: CMD6 of HS_TIMING, then the host switches to HS200 timing at the
// high speed clock, then CMD13. The clock goes to 200 MHz in the data clock
// row, and tuning runs after it as the last row, the order of
// mmc_select_timing and mmc_hs200_tuning in mmc_init_card.

// CMD6 SWITCH of HS_TIMING to HS200, with driver strength 0 in the upper
// bits (MMC_HS_TIMING_DRIVER_SHIFT). Runs only when HS200 is the target
// timing (__TargetTiming). Otherwise this step and the other HS200 steps are
// skipped. From here on, a failed command fails setup with
// SDCardSetupTimingFailed for HS200. The slot then blocks HS200, and the
// next setup uses high speed. The busy timeout is GENERIC_CMD6_TIME, as in
// Linux. Fails on any error.
static SDStart_t
__Hs200SwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint8_t   value;

    if (__TargetTiming(card) != SDBusTimingMmcHs200) {
        return SDStartSkip();
    }
    SDSetupBeginTimingPart(card, SDBusTimingMmcHs200);
    value = (uint8_t)(MMC_HS_TIMING_HS200 | (MMC_DRIVER_STRENGTH_DEFAULT << MMC_HS_TIMING_DRIVER_SHIFT));
    __PrepareSwitch(card, request, MMC_EXT_CSD_HS_TIMING, value, __SwitchTimeoutUs(card, 0, 0));
    return SDStartSubmit();
}

// Host HS200 timing. No command. The device has switched, so the host
// follows with HS200 timing and raises the clock to the high speed rate
// (__TimingClockHz), within the limits of SDSetupDataClockLimit. Linux does
// the same before its CMD13, because some devices do not answer CMD13
// reliably at the setup clock once they run at HS200. The full 200 MHz comes
// in the data clock row. A failure leaves device and host at different
// timings. Setup then fails as a host failure, and the device must be set
// up again from power off.
static SDStart_t
__Hs200HostTimingStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    uint32_t  clockHz;
    oserr_t   oserr;

    (void)request;
    if (__TargetTiming(card) != SDBusTimingMmcHs200) {
        return SDStartSkip();
    }
    clockHz = SDSetupDataClockLimit(card, __TimingClockHz(card, SDBusTimingHighSpeed));
    oserr = SDSetupSetBus(card, clockHz, card->Width, SDBusTimingMmcHs200, SDBusPowerOn);
    if (oserr != OS_EOK) {
        return SDStartFail(oserr);
    }
    TRACE("MMC: device and host use HS200 timing at %u Hz", card->ClockHz);
    return SDStartNoCommand();
}

// CMD13 SEND_STATUS after the switch of HS_TIMING, at HS200 timing and the
// high speed clock. This is the only CMD13 at HS200 (see
// __FinalStatusStart). The host is not tuned yet and samples the response
// at its untuned point, so a CRC error of the response alone proves nothing
// about the switch. Linux lets it pass (mmc_switch_status(card, false) in
// mmc_select_hs200), with the comment "If there really is a problem, we
// would expect tuning will fail".
// - Only a command CRC error (OS_EDEVFAULT with TransportErrors equal to
//   SD_TRANSPORT_COMMAND_CRC): WARNING, and go on. Tuning decides.
// - Otherwise as SDSetupStatusFinish: SWITCH_ERROR, another state than
//   transfer, a timeout or any other error fails the HS200 part.
static SDStart_t
__Hs200StatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (__TargetTiming(card) != SDBusTimingMmcHs200) {
        return SDStartSkip();
    }
    SDCardPrepareStatus(card, request);
    return SDStartSubmit();
}

static SDVerdict_t
__Hs200StatusFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    if (result->Status == OS_EDEVFAULT && result->TransportErrors == SD_TRANSPORT_COMMAND_CRC) {
        WARNING("MMC: the CMD13 after the switch to HS200 had a CRC error before tuning, going on to tuning");
        return SDVerdictNext();
    }
    return SDSetupStatusFinish(context, result);
}

/////////////////////////////////////////////////////////////////////////////
// High speed.

// CMD6 SWITCH of HS_TIMING to high speed. Runs only when high speed is the
// target timing (__TargetTiming), so not when a faster timing was chosen,
// not even HS400 with enhanced strobe, which has its own rows. Otherwise
// this step and the other high speed steps are skipped. From here on, a
// failed command fails setup with SDCardSetupTimingFailed for high speed.
// Fails on any error.
static SDStart_t
__HighSpeedSwitchStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (__TargetTiming(card) != SDBusTimingHighSpeed) {
        return SDStartSkip();
    }
    SDSetupBeginTimingPart(card, SDBusTimingHighSpeed);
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

    if (__TargetTiming(card) != SDBusTimingHighSpeed) {
        return SDStartSkip();
    }
    SDCardPrepareStatus(card, request);
    return SDStartSubmit();
}

// Host high speed timing. No command. Switches the host to high-speed
// timing, still at the setup clock and with the current bus width. The clock
// is raised in the data clock step, after CMD13. The device has already
// switched, so a failure leaves device and host at different timings. Setup
// then fails as a host failure, and the device must be set up again from
// power off.
static SDStart_t
__HighSpeedHostTimingStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;
    oserr_t   oserr;

    (void)request;
    if (__TargetTiming(card) != SDBusTimingHighSpeed) {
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
// Final status and clock.

// CMD13 SEND_STATUS (SDSetupStatusStart) with every change made. Skipped at
// HS200 and at HS400 with enhanced strobe. There the timing part ends with a
// CMD13 that has just checked the device at the same timing and clock.
// At HS200 a second one before tuning could also fail on a CRC error that
// tuning would fix. Linux sends no second CMD13 at either timing.
static SDStart_t
__FinalStatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (card->Timing == SDBusTimingMmcHs200 || card->Timing == SDBusTimingMmcHs400Es) {
        return SDStartSkip();
    }
    return SDSetupStatusStart(card, request);
}

// Data clock. No command. Raises the clock to the data rate of the timing
// the device runs at (__TimingClockHz), within the limits of
// SDSetupDataClockStart: 26 MHz at default timing, 52 or 26 MHz at high
// speed, and 200 MHz at HS200 and at HS400 with enhanced strobe. This is the
// last SetBus call of setup. At HS200 the tuning step follows, and SetBus
// would drop its result. At HS400 with enhanced strobe no command follows,
// as in Linux, where mmc_set_bus_speed is the last step of
// mmc_select_timing.
static SDStart_t
__DataClockStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    (void)request;
    return SDSetupDataClockStart(card, __TimingClockHz(card, card->Timing));
}

/////////////////////////////////////////////////////////////////////////////
// Tuning.

// CMD21 SEND_TUNING_BLOCK, sent as one tuning request (SDDataTuning in
// host.h). Only at HS200, and skipped at every other timing. At HS400 with
// enhanced strobe the host samples with the device's strobe and has nothing
// to tune. The host sends CMD21 as often as it needs, checks each block
// itself and completes the request once. The tuning block is 128 bytes on
// eight lines and 64 bytes on four. Tuning runs at the final clock, after
// the data clock step, as mmc_hs200_tuning runs after mmc_select_timing in
// Linux.
// - Success: the host samples at its tuned point, and setup ends with the
//   device ready.
// - OS_ETIMEOUT (a block did not arrive) or OS_EDEVFAULT (the host found no
//   sampling point): fail. The HS200 part began with the CMD6, so setup
//   ends with SDCardSetupTimingFailed for HS200.
// Only the status counts. The host does not deliver the responses of the
// tuning commands (host.h), because it read each of them at a sampling point
// it was still trying out. Linux does not look at them either.
static SDStart_t
__TuningStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDCard_t* card = context;

    if (card->Timing != SDBusTimingMmcHs200) {
        return SDStartSkip();
    }

    SDSetupPrepareCommand(
        card,
        request,
        MMC_CMD_SEND_TUNING_BLOCK_HS200,
        0,
        SDResponseR1
    );
    request->Direction = SDDataTuning;
    request->StopPolicy = SDStopNone;
    request->BlockSize = MMC_TUNING_BLOCK_SIZE_4_LINES;
    if (card->Width == SDBusWidth8) {
        request->BlockSize = MMC_TUNING_BLOCK_SIZE_8_LINES;
    }
    request->BlockCount = 1;
    request->DataTimeoutUs = __TUNING_TIMEOUT_US;
    return SDStartSubmit();
}

static SDVerdict_t
__TuningFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    (void)context;
    if (result->Status != OS_EOK) {
        return SDVerdictFail(result->Status);
    }
    TRACE("MMC: the host has tuned its sampling point for HS200");
    return SDVerdictNext();
}

/////////////////////////////////////////////////////////////////////////////
// The setup sequence, one row per step, in the order they run. Rows without
// a Finish function send no command. When a Start function fails, no command
// reached the device, and setup reports SDCardSetupHostFailed. The SDSetup*
// functions are shared with SD setup (setup.h). The last CMD13
// (SDSetupStatusFinish) confirms that the device is in the transfer state
// and ready for data. A failure there counts against the last feature that
// changed the bus (SDCardSetupPart). At HS200 and at HS400 with enhanced
// strobe the last CMD13 of the timing part is the last one, and the final
// CMD13 row is skipped (__FinalStatusStart).
//
// Tuning must stay the last row. Every SetBus call drops the tuning result
// (host.h), so no row with a SetBus call may come after it.

static const SDStep_t g_setupSteps[] = {
    [__StepBusSetup]               = { "bus setup",                             __BusSetupStart,               NULL },
    [__StepGoIdle]                 = { "CMD0 GO_IDLE_STATE",                    SDSetupGoIdleStart,            SDSetupGoIdleFinish },
    [__StepOperatingCondition]     = { "CMD1 SEND_OP_COND",                     __OperatingConditionStart,     __OperatingConditionFinish },
    [__StepIdentify]               = { "CMD2 ALL_SEND_CID",                     SDSetupIdentifyStart,          SDSetupIdentifyFinish },
    [__StepRelativeAddress]        = { "CMD3 SET_RELATIVE_ADDR",                __RelativeAddressStart,        SDSetupAcceptedFinish },
    [__StepCardData]               = { "CMD9 SEND_CSD",                         SDSetupCardDataStart,          __CardDataFinish },
    [__StepSelect]                 = { "CMD7 SELECT_CARD",                      SDSetupSelectStart,            SDSetupAcceptedFinish },
    [__StepBlockLength]            = { "CMD16 SET_BLOCKLEN",                    SDSetupBlockLengthStart,       SDSetupAcceptedFinish },
    [__StepExtCsd]                 = { "CMD8 SEND_EXT_CSD",                     __ExtCsdStart,                 __ExtCsdFinish },
    [__StepPartitionSwitch]        = { "CMD6 SWITCH PARTITION_CONFIG",          __PartitionSwitchStart,        SDSetupAcceptedFinish },
    [__StepPartitionStatus]        = { "CMD13 after PARTITION_CONFIG",          __PartitionStatusStart,        __PartitionStatusFinish },
    [__StepCacheSwitch]            = { "CMD6 SWITCH CACHE_CTRL",                __CacheSwitchStart,            SDSetupAcceptedFinish },
    [__StepCacheStatus]            = { "CMD13 after CACHE_CTRL",                __CacheStatusStart,            __CacheStatusFinish },
    [__StepBusWidthSwitch]         = { "CMD6 SWITCH BUS_WIDTH",                 __BusWidthSwitchStart,         SDSetupAcceptedFinish },
    [__StepBusWidthStatus]         = { "CMD13 after BUS_WIDTH",                 __BusWidthStatusStart,         SDSetupStatusFinish },
    [__StepHostBusWidth]           = { "host bus width",                        __HostBusWidthStart,           NULL },
    [__StepExtCsdCheck]            = { "CMD8 SEND_EXT_CSD on the new width",    __ExtCsdCheckStart,            __ExtCsdCheckFinish },
    [__StepHs400EsHighSpeed]       = { "CMD6 SWITCH HS_TIMING to HS for HS400", __Hs400EsHighSpeedSwitchStart, SDSetupAcceptedFinish },
    [__StepHs400EsHighSpeedHost]   = { "host high speed timing for HS400",      __Hs400EsHighSpeedHostStart,   NULL },
    [__StepHs400EsHighSpeedStatus] = { "CMD13 after HS_TIMING to HS for HS400", __Hs400EsStatusStart,          SDSetupStatusFinish },
    [__StepHs400EsBusWidth]        = { "CMD6 SWITCH BUS_WIDTH for HS400",       __Hs400EsBusWidthSwitchStart,  SDSetupAcceptedFinish },
    [__StepHs400EsBusWidthStatus]  = { "CMD13 after BUS_WIDTH for HS400",       __Hs400EsStatusStart,          SDSetupStatusFinish },
    [__StepHs400EsSwitch]          = { "CMD6 SWITCH HS_TIMING to HS400",        __Hs400EsSwitchStart,          SDSetupAcceptedFinish },
    [__StepHs400EsHostTiming]      = { "host HS400 timing with strobe",         __Hs400EsHostTimingStart,      NULL },
    [__StepHs400EsStatus]          = { "CMD13 after HS_TIMING to HS400",        __Hs400EsStatusStart,          SDSetupStatusFinish },
    [__StepHs200Switch]            = { "CMD6 SWITCH HS_TIMING to HS200",        __Hs200SwitchStart,            SDSetupAcceptedFinish },
    [__StepHs200HostTiming]        = { "host HS200 timing",                     __Hs200HostTimingStart,        NULL },
    [__StepHs200Status]            = { "CMD13 after HS_TIMING to HS200",        __Hs200StatusStart,            __Hs200StatusFinish },
    [__StepHighSpeedSwitch]        = { "CMD6 SWITCH HS_TIMING",                 __HighSpeedSwitchStart,        SDSetupAcceptedFinish },
    [__StepHighSpeedStatus]        = { "CMD13 after HS_TIMING",                 __HighSpeedStatusStart,        SDSetupStatusFinish },
    [__StepHighSpeedHostTiming]    = { "host high speed timing",                __HighSpeedHostTimingStart,    NULL },
    [__StepStatus]                 = { "CMD13 SEND_STATUS",                     __FinalStatusStart,            SDSetupStatusFinish },
    [__StepWriteProtect]           = { "write protect",                         SDSetupWriteProtectStart,      NULL },
    [__StepDataClock]              = { "data clock",                            __DataClockStart,              NULL },
    [__StepTuning]                 = { "CMD21 SEND_TUNING_BLOCK",               __TuningStart,                 __TuningFinish },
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
