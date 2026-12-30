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
 * SDHCI engine, what the host can do: the capability registers, the input
 * clock and the board values on top of them, the check for hosts the engine
 * cannot run, the DMA table format, and the limits for the card layer. See
 * capabilities.h for the order in which setup runs them.
 *
 * Logging: each failure is logged once, where it is detected, with the device
 * ID. Callers propagate the error without logging it again.
 */

#define __TRACE
#include <os/syslog.h>
#include <string.h>

#include "access.h"
#include "capabilities.h"
#include "controller.h"
#include "registers.h"

// The SD UHS-I timings a host lists in its capability register. SDR12 and
// SDR25 have no bit there. A host with any of these runs them too.
#define __SD_UHS_FAST_MODES (SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_DDR50)

// Room for the names of all five SD UHS timings in the setup line, each
// with a space before it (31 characters), and the end of the string.
#define __SD_UHS_TEXT_SIZE 40U

static bool
__HasAdma2(
    _In_ enum SDHCIDmaEngineType engine)
{
    return engine == SDHCI_DMA_ENGINE_ADMA2 || engine == SDHCI_DMA_ENGINE_ADMA2_64;
}

static oserr_t
__ApplyInputClock(
    _In_ SDHCIController_t* controller)
{
    uint32_t capabilityClockHz = controller->Capabilities.BaseClockHz;
    uint32_t clockHz = 0;
    oserr_t  status;

    if (controller->Board->GetInputClock == NULL) {
        if (capabilityClockHz == 0) {
            ERROR("SDHCI %u: capabilities report no base clock and the %s slot has no other source",
                controller->Device->Id, controller->Board->Name);
            return OS_ENOTSUPPORTED;
        }
        return OS_EOK;
    }

    // Read once, so bring-up sees the capability value next to the rate the
    // board gives the controller.
    status = controller->Board->GetInputClock(controller, &clockHz);
    if (status != OS_EOK) {
        // The board hook has logged the reason. A host that reports its own
        // base clock can still run with it.
        if (capabilityClockHz != 0) {
            WARNING("SDHCI %u: no platform input clock (%u), using the capability base clock of %u Hz",
                controller->Device->Id, status, capabilityClockHz);
            return OS_EOK;
        }
        return status;
    }

    NOTICE("SDHCI %u: base clock %u Hz in the capabilities, platform input clock %u Hz",
        controller->Device->Id, capabilityClockHz, clockHz);
    if (capabilityClockHz != 0) {
        // The capability value stays in use. A difference is worth a line,
        // because one of the two is wrong.
        if (clockHz != 0 && capabilityClockHz != clockHz) {
            WARNING("SDHCI %u: capability base clock %u Hz and platform input clock %u Hz differ, using %u Hz",
                controller->Device->Id, capabilityClockHz, clockHz, capabilityClockHz);
        }
        return OS_EOK;
    }

    if (clockHz == 0) {
        ERROR("SDHCI %u: platform reports an input clock of 0 Hz", controller->Device->Id);
        return OS_ENOTSUPPORTED;
    }
    controller->Capabilities.BaseClockHz = clockHz;
    return OS_EOK;
}

static uint32_t
__WiredWidths(
    _In_ enum SDBusWidth wiredWidth)
{
    switch (wiredWidth) {
        case SDBusWidth1: return SD_HOST_BUS_WIDTH_1;
        case SDBusWidth4: return SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4;
        case SDBusWidth8: return SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4 | SD_HOST_BUS_WIDTH_8;
        default: return 0;
    }
}

oserr_t
SDHCICapabilitiesApplyBoardValues(
    _In_ SDHCIController_t* controller)
{
    SDHCICapabilities_t* capabilities = &controller->Capabilities;
    SDHCIBoardValues_t*   values = &controller->BoardValues;
    uint32_t             wiredWidths;
    oserr_t              status;

    memset(values, 0, sizeof(SDHCIBoardValues_t));
    status = controller->Board->DescribeBoard(controller, capabilities, values);
    if (status != OS_EOK) {
        return status;
    }

    wiredWidths = __WiredWidths(values->WiredBusWidth);
    if (wiredWidths == 0) {
        ERROR("SDHCI %u: %s slot wired bus width %u is not 1, 4 or 8",
            controller->Device->Id, controller->Board->Name, values->WiredBusWidth);
        return OS_ENOTSUPPORTED;
    }

    // The host may support more data lines than the slot is wired for.
    capabilities->BusWidths &= wiredWidths;

    // The board says whether the slot is removable. A capability register's
    // slot type can be wrong: a Raspberry Pi 4 host reads "embedded", while
    // its slot takes a removable microSD card.
    if (values->Removable) {
        capabilities->HostFlags |= SD_HOST_FLAG_REMOVABLE;
    } else {
        capabilities->HostFlags &= ~SD_HOST_FLAG_REMOVABLE;
    }

    // Only the board knows whether a write protect switch is wired.
    if ((values->Flags & SDHCI_BOARD_WRITE_PROTECT) != 0) {
        capabilities->HostFlags |= SD_HOST_FLAG_WRITE_PROTECT;
    } else {
        capabilities->HostFlags &= ~SD_HOST_FLAG_WRITE_PROTECT;
    }

    // A board limit ("max-frequency") lowers the highest card clock.
    if (values->MaximumClockHz != 0 && values->MaximumClockHz < capabilities->MaximumClockHz) {
        capabilities->MaximumClockHz = values->MaximumClockHz;
    }

    // HS200 runs at up to 200 MHz, which only a board wired and qualified
    // for it can carry. The host's SDR104 bit says nothing about the board.
    if ((values->Flags & SDHCI_BOARD_MMC_HS200) == 0) {
        capabilities->Timings &= ~SD_HOST_TIMING_MMC_HS200;
    }
    return OS_EOK;
}

oserr_t
SDHCICapabilitiesRead(
    _In_ SDHCIController_t* controller)
{
    SDHCIRawCapabilities_t* raw = &controller->RawCapabilities;
    oserr_t                 status;

    // The capabilities high word exists from version 3. Before that the
    // offset is reserved and is not read.
    raw->Version = SDHCIRead16(controller, SDHCI_HOST_VERSION);
    raw->Capabilities = SDHCIRead32(controller, SDHCI_CAPABILITIES);
    if ((raw->Version & SDHCI_HOST_VERSION_SPEC_MASK) >= SDHCI_SPEC_300) {
        raw->Capabilities1 = SDHCIRead32(controller, SDHCI_CAPABILITIES1);
    }
    TRACE("SDHCI %u: host version 0x%04x, capabilities 0x%08x 0x%08x",
        controller->Device->Id, raw->Version, raw->Capabilities, raw->Capabilities1);

    memset(&controller->Capabilities, 0, sizeof(SDHCICapabilities_t));
    status = controller->Variant->InterpretCapabilities(controller, raw, &controller->Capabilities);
    if (status != OS_EOK) {
        return status;
    }

    // The variant has corrected what the controller reports. The board hooks
    // then add the input clock, which only the bus and the board know. The
    // board values come later (SDHCICapabilitiesApplyBoardValues), after the
    // board hooks have chosen the signaling voltage.
    return __ApplyInputClock(controller);
}

oserr_t
SDHCICapabilitiesCheckHost(
    _In_ SDHCIController_t* controller)
{
    const SDHCICapabilities_t* capabilities = &controller->Capabilities;

    // Every data transfer uses ADMA2. PIO is excluded and SDMA has no backend.
    if (!__HasAdma2(capabilities->DmaEngine)) {
        ERROR("SDHCI %u: host has no ADMA2, and PIO and SDMA are not implemented",
            controller->Device->Id);
        return OS_ENOTSUPPORTED;
    }

    if ((capabilities->Voltages & SDHCI_CAPS_VOLTAGE_330) == 0) {
        ERROR("SDHCI %u: host cannot supply 3.3 V, the only voltage in scope",
            controller->Device->Id);
        return OS_ENOTSUPPORTED;
    }

    if (capabilities->BaseClockHz == 0) {
        ERROR("SDHCI %u: base clock is zero", controller->Device->Id);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
SDHCICapabilitiesSelectSignal(
    _In_ SDHCIController_t* controller)
{
    enum SDBusSignal signal = SDBusSignal330;
    oserr_t          status;

    // Board hooks without this one always signal at 3.3 V, as on a PCI host.
    // The hook logs its own failure (board.h).
    if (controller->Board->SelectSignalVoltage != NULL) {
        status = controller->Board->SelectSignalVoltage(controller, &signal);
        if (status != OS_EOK) {
            return status;
        }
    }
    if (signal != SDBusSignal330 && signal != SDBusSignal180) {
        ERROR("SDHCI %u: the %s slot reports an unknown signaling voltage %u",
            controller->Device->Id, controller->Board->Name, (uint32_t)signal);
        return OS_EPROTOCOL;
    }

    // The 1.8 V signaling enable bit lives in host control 2, which exists
    // from version 3. No capability bit says whether the lines can run at
    // 1.8 V. The capability register's 1.8 V bit (SDHCI_CAPS_VOLTAGE_180) is
    // about the card supply in the power control register, which stays at
    // 3.3 V. Linux decides it from the modes the host and the device tree
    // enable (SDHCI_SIGNALING_180 in sdhci_setup_host). The read back of the
    // bit at card power on shows whether the host took it.
    if (signal == SDBusSignal180 && controller->Capabilities.SpecVersion < SDHCI_SPEC_300) {
        ERROR("SDHCI %u: the %s slot signals at 1.8 V, but host version 0x%02x has no host control 2",
            controller->Device->Id, controller->Board->Name, controller->Capabilities.SpecVersion);
        return OS_ENOTSUPPORTED;
    }
    controller->Capabilities.Signal = signal;
    TRACE("SDHCI %u: the %s slot signals at %s",
        controller->Device->Id, controller->Board->Name, SDHCIBusSignalText(signal));
    return OS_EOK;
}

void
SDHCICapabilitiesSelectDmaFormat(
    _In_ SDHCIController_t* controller)
{
    uint64_t addressLimit = UINT32_MAX;

    // The 32-bit format works on every ADMA2 host. The 64-bit format needs
    // both the host capability and a variant whose bus is known to carry the
    // upper address bits (SDHCI_VARIANT_ADMA2_64 in variant.h).
    controller->Dma.Format = SDHCIAdmaFormat32;
    if (controller->Capabilities.DmaEngine == SDHCI_DMA_ENGINE_ADMA2_64 &&
        (controller->Variant->Flags & SDHCI_VARIANT_ADMA2_64) != 0) {
        controller->Dma.Format = SDHCIAdmaFormat64;
        addressLimit = UINT64_MAX;
    }
    
    if (controller->Capabilities.DmaAddressLimit < addressLimit) {
        addressLimit = controller->Capabilities.DmaAddressLimit;
    }
    controller->Dma.AddressLimit = addressLimit;
}

static oserr_t
__DeriveClockLimits(
    _In_ SDHCIController_t* controller)
{
    const SDHCICapabilities_t* capabilities = &controller->Capabilities;
    SDHostLimits_t*            limits = &controller->Host.Limits;
    uint32_t                   maximumDivisor;
    uint32_t                   maximum;
    uint32_t                   minimum;

    maximumDivisor = capabilities->SpecVersion >= SDHCI_SPEC_300 ?
        SDHCI_CLOCK_DIVIDER_MAXIMUM_V3 : SDHCI_CLOCK_DIVIDER_MAXIMUM_V2;

    // The fastest clock is the base clock itself. Without high speed timing
    // the host is only specified up to the default speed of 25 MHz. HS200
    // needs no limit of its own: a 200 MHz base clock gives the full 200 MHz,
    // and a slower base clock gives a slower HS200, which the device takes.
    maximum = capabilities->BaseClockHz;
    if ((capabilities->Timings & SD_HOST_TIMING_HIGH_SPEED) == 0 && maximum > SDHCI_DEFAULT_SPEED_CLOCK_HZ) {
        maximum = SDHCI_DEFAULT_SPEED_CLOCK_HZ;
    }
    if (capabilities->MaximumClockHz < maximum) {
        maximum = capabilities->MaximumClockHz;
    }

    // The slowest clock is the base clock divided by the largest divisor,
    // rounded up so that a request of exactly this rate can be met.
    minimum = (uint32_t)(((uint64_t)capabilities->BaseClockHz + maximumDivisor - 1U) / maximumDivisor);
    if (capabilities->MinimumClockHz > minimum) {
        minimum = capabilities->MinimumClockHz;
    }

    if (minimum > SDHCI_INITIAL_CLOCK_LIMIT_HZ || minimum > maximum) {
        ERROR("SDHCI %u: clock range %u to %u Hz does not allow card initialization at %u Hz or below",
            controller->Device->Id, minimum, maximum, SDHCI_INITIAL_CLOCK_LIMIT_HZ);
        return OS_ENOTSUPPORTED;
    }
    limits->MaximumClockHz = maximum;
    limits->MinimumClockHz = minimum;
    return OS_EOK;
}

// Whether the host can run MMC HS400 with enhanced strobe. No capability bit
// says so, so the engine decides it from what the variant, the board and the
// slot report. All of these must hold:
// - The board allows it (SDHCI_BOARD_MMC_HS400_ES).
// - The variant can sample with the device's strobe
//   (SDHCI_VARIANT_ENHANCED_STROBE).
// - Host version 3.00 or later, which has host control 2 for the bus speed
//   mode.
// - The host lists high speed. MMC setup runs the device at high speed on
//   its way to HS400 (mmc_setup.c), and without high speed the card clock
//   stays at or below 25 MHz.
// - The slot is wired for eight data lines. HS400 has no other width.
// - The slot signals at 1.8 V, for the same reason as HS200 (see
//   __DeriveTimings).
// One TRACE line says that the timing is available, or names the first
// condition that kept it out, in the order above.
static bool
__AllowsHs400Es(
    _In_ SDHCIController_t* controller)
{
    const SDHCICapabilities_t* capabilities = &controller->Capabilities;

    if ((controller->BoardValues.Flags & SDHCI_BOARD_MMC_HS400_ES) == 0) {
        TRACE("SDHCI %u: no MMC HS400 with enhanced strobe, the %s board does not allow it",
            controller->Device->Id, controller->Board->Name);
        return false;
    }

    if ((controller->Variant->Flags & SDHCI_VARIANT_ENHANCED_STROBE) == 0) {
        TRACE("SDHCI %u: no MMC HS400 with enhanced strobe, the %s variant cannot sample with the strobe",
            controller->Device->Id, controller->Variant->Name);
        return false;
    }

    if (capabilities->SpecVersion < SDHCI_SPEC_300) {
        TRACE("SDHCI %u: no MMC HS400 with enhanced strobe, host version 0x%02x has no host control 2",
            controller->Device->Id, capabilities->SpecVersion);
        return false;
    }

    if ((capabilities->Timings & SD_HOST_TIMING_HIGH_SPEED) == 0) {
        TRACE("SDHCI %u: no MMC HS400 with enhanced strobe, the host does not list high speed",
            controller->Device->Id);
        return false;
    }

    if ((capabilities->BusWidths & SD_HOST_BUS_WIDTH_8) == 0) {
        TRACE("SDHCI %u: no MMC HS400 with enhanced strobe, the slot has no eight data lines",
            controller->Device->Id);
        return false;
    }

    if (capabilities->Signal != SDBusSignal180) {
        TRACE("SDHCI %u: no MMC HS400 with enhanced strobe, the slot signals at %s",
            controller->Device->Id, SDHCIBusSignalText(capabilities->Signal));
        return false;
    }
    
    TRACE("SDHCI %u: MMC HS400 with enhanced strobe available", controller->Device->Id);
    return true;
}

// Whether an SD card may switch the slot's lines from 3.3 V to 1.8 V for the
// SD UHS-I timings, so the slot lists both signaling voltages. All of these
// must hold:
// - The slot powers up at 3.3 V. A slot fixed at 1.8 V has nothing to
//   switch, and an SD card cannot start there.
// - The board can switch the lines while the card has power
//   (SDHCI_BOARD_SIGNAL_SWITCH).
// - Host version 3.00 or later, which has the 1.8 V bit in host control 2.
// - The host lists at least one of SDR50, SDR104 and DDR50. SDR12 and SDR25
//   alone are no faster than default speed and high speed at 3.3 V. Linux's
//   sdhci_setup_host gives the host 1.8 V signaling for the same modes.
// - The slot is wired for four data lines. Every SD UHS timing needs them.
// When one is missing, one TRACE line names the first in the order above.
// SDHCICapabilitiesDeriveLimits logs the line for success, with the timings.
static bool
__AllowsSdUhs(
    _In_ SDHCIController_t* controller)
{
    const SDHCICapabilities_t* capabilities = &controller->Capabilities;

    if (capabilities->Signal != SDBusSignal330) {
        TRACE("SDHCI %u: no SD UHS-I, the lines power up at %s",
            controller->Device->Id, SDHCIBusSignalText(capabilities->Signal));
        return false;
    }

    if ((controller->BoardValues.Flags & SDHCI_BOARD_SIGNAL_SWITCH) == 0) {
        TRACE("SDHCI %u: no SD UHS-I, the %s board cannot switch the lines to 1.8 V",
            controller->Device->Id, controller->Board->Name);
        return false;
    }

    if (capabilities->SpecVersion < SDHCI_SPEC_300) {
        TRACE("SDHCI %u: no SD UHS-I, host version 0x%02x has no host control 2",
            controller->Device->Id, capabilities->SpecVersion);
        return false;
    }

    if ((capabilities->Timings & __SD_UHS_FAST_MODES) == 0) {
        TRACE("SDHCI %u: no SD UHS-I, the host lists none of SDR50, SDR104 and DDR50",
            controller->Device->Id);
        return false;
    }

    if ((capabilities->BusWidths & SD_HOST_BUS_WIDTH_4) == 0) {
        TRACE("SDHCI %u: no SD UHS-I, the slot has no four data lines", controller->Device->Id);
        return false;
    }
    return true;
}

// The SD UHS-I timings of a slot that lists both voltages. SDR12 and SDR25
// always, and SDR50, SDR104 and DDR50 as the host lists them. A host that
// lists SDR104 also gets SDR50. Linux's sdhci_setup_host does both, with
// the comments "Any UHS-I mode in caps implies SDR12 and SDR25 support" and
// "SDR104 supports also implies SDR50 support".
static uint32_t
__SdUhsTimings(
    _In_ const SDHCICapabilities_t* capabilities)
{
    uint32_t timings = SD_HOST_TIMING_SD_SDR12 | SD_HOST_TIMING_SD_SDR25;

    timings |= capabilities->Timings & __SD_UHS_FAST_MODES;
    if ((capabilities->Timings & SD_HOST_TIMING_SD_SDR104) != 0) {
        timings |= SD_HOST_TIMING_SD_SDR50;
    }
    return timings;
}

static uint32_t
__DeriveTimings(
    _In_ SDHCIController_t* controller,
    _In_ bool               sdUhs)
{
    const SDHCICapabilities_t* capabilities = &controller->Capabilities;
    uint32_t                   timings = capabilities->Timings | SD_HOST_TIMING_DEFAULT;

    // The engine's switch from 3.3 V to 1.8 V serves SD cards only (CMD11).
    // MMC setup has no voltage switch, so HS200 needs a slot that signals at
    // 1.8 V from power on. The host and the board conditions were applied
    // to Capabilities.Timings when the capabilities were read.
    if (capabilities->Signal != SDBusSignal180) {
        timings &= ~SD_HOST_TIMING_MMC_HS200;
    }

    // The SD UHS bits of the variant are only the host's modes. The slot
    // decides whether an SD card can use them (__AllowsSdUhs).
    timings &= ~SD_HOST_TIMINGS_SD_UHS;
    if (sdUhs) {
        timings |= __SdUhsTimings(capabilities);
    }

    // One line at setup says which condition kept HS200 out, for whoever
    // brings up a board. The board condition is named first, because it is
    // also the one that cleared the host's bit.
    if ((timings & SD_HOST_TIMING_MMC_HS200) != 0) {
        TRACE("SDHCI %u: MMC HS200 available", controller->Device->Id);
    } else if ((controller->BoardValues.Flags & SDHCI_BOARD_MMC_HS200) == 0) {
        TRACE("SDHCI %u: no MMC HS200, the %s board does not allow it",
            controller->Device->Id, controller->Board->Name);
    } else if ((capabilities->Timings & SD_HOST_TIMING_MMC_HS200) == 0) {
        TRACE("SDHCI %u: no MMC HS200, the host does not list SDR104", controller->Device->Id);
    } else {
        TRACE("SDHCI %u: no MMC HS200, the slot signals at %s",
            controller->Device->Id, SDHCIBusSignalText(capabilities->Signal));
    }

    // HS400 with enhanced strobe comes from the engine alone. A bit that a
    // variant set anyway is dropped (see SDHCICapabilities_t.Timings).
    timings &= ~SD_HOST_TIMING_MMC_HS400_ES;
    if (__AllowsHs400Es(controller)) {
        timings |= SD_HOST_TIMING_MMC_HS400_ES;
    }
    return timings;
}

// The timings at which the host tunes, out of the listed timings. HS200 and
// SD SDR104 always, SD SDR50 when the capability register asks for it, and
// SD DDR50 too. Linux's sdhci_execute_tuning tunes at the same timings: it
// names SDR104 and DDR50 always, and SDR50 with SDHCI_SDR50_NEEDS_TUNING.
// HS400 with enhanced strobe samples with the strobe and never tunes.
static uint32_t
__DeriveTuningTimings(
    _In_ const SDHCICapabilities_t* capabilities,
    _In_ uint32_t                   timings)
{
    uint32_t tuningTimings = SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_DDR50;

    if (capabilities->Sdr50NeedsTuning) {
        tuningTimings |= SD_HOST_TIMING_SD_SDR50;
    }
    return timings & tuningTimings;
}

// The short name of one SD UHS timing, for the setup line.
typedef struct __TimingName {
    uint32_t    Bit;
    const char* Name;
} __TimingName_t;

static const __TimingName_t g_sdUhsNames[] = {
    { SD_HOST_TIMING_SD_SDR12,  " SDR12" },
    { SD_HOST_TIMING_SD_SDR25,  " SDR25" },
    { SD_HOST_TIMING_SD_SDR50,  " SDR50" },
    { SD_HOST_TIMING_SD_DDR50,  " DDR50" },
    { SD_HOST_TIMING_SD_SDR104, " SDR104" }
};

// Writes the names of the SD UHS timings in timings into text, each with a
// space before it, or " none" when there is none. text holds
// __SD_UHS_TEXT_SIZE bytes.
static void
__SdUhsText(
    _In_  uint32_t timings,
    _Out_ char*    text)
{
    size_t i;

    text[0] = '\0';
    for (i = 0; i < sizeof(g_sdUhsNames) / sizeof(g_sdUhsNames[0]); i++) {
        if ((timings & g_sdUhsNames[i].Bit) != 0) {
            strcat(text, g_sdUhsNames[i].Name);
        }
    }
    if (text[0] == '\0') {
        strcpy(text, " none");
    }
}

// One TRACE line with the SD UHS timings and the ones of them that tune, so
// whoever brings up a board sees what the card layer may use.
static void
__LogSdUhs(
    _In_ SDHCIController_t*    controller,
    _In_ const SDHostLimits_t* limits)
{
    char timings[__SD_UHS_TEXT_SIZE];
    char tuning[__SD_UHS_TEXT_SIZE];

    __SdUhsText(limits->Timings, timings);
    __SdUhsText(limits->TuningTimings, tuning);
    TRACE("SDHCI %u: SD UHS-I available at 3.3 V and 1.8 V, timings%s, tuning at%s",
        controller->Device->Id, timings, tuning);
}

// One TRACE line with the re-tuning mode and the timer count field of the
// capability register, for whoever brings up a board. Both come from the
// raw register value, which is read here for the log only. The variant
// decides whether the event is used (SDHCICapabilities_t.RetuneInterrupt).
// A host that asks for timed re-tuning (mode 1 with a timer) and tunes at
// some timing gets one NOTICE line, because the engine does not run that
// timer. Such a host is tuned again only after a request failed with a CRC
// error (the card layer's rule, see SDResultHasCrcError in ddk/sd/host.h). A
// host before version 3.00 has no field to log.
static void
__LogRetuning(
    _In_ SDHCIController_t*    controller,
    _In_ const SDHostLimits_t* limits)
{
    uint32_t capabilities1 = controller->RawCapabilities.Capabilities1;
    uint32_t mode;
    uint32_t timer;

    if (controller->Capabilities.SpecVersion < SDHCI_SPEC_300) {
        return;
    }
    mode = (capabilities1 & SDHCI_CAPS1_RETUNING_MODE_MASK) >> SDHCI_CAPS1_RETUNING_MODE_SHIFT;
    timer = (capabilities1 & SDHCI_CAPS1_RETUNING_TIMER_MASK) >> SDHCI_CAPS1_RETUNING_TIMER_SHIFT;

    // The field holds the mode minus one.
    TRACE("SDHCI %u: re-tuning mode %u, timer count field %u, re-tuning event %s",
        controller->Device->Id, mode + 1U, timer, controller->Capabilities.RetuneInterrupt ? "watched" : "not used");
    if (mode == SDHCI_CAPS1_RETUNING_MODE_1 && timer != 0 && limits->TuningTimings != 0) {
        NOTICE("SDHCI %u: the host asks to be tuned again every %u s (re-tuning mode 1), which is not "
            "implemented, it is tuned again only after a CRC error", controller->Device->Id, 1U << (timer - 1U));
    }
}

oserr_t
SDHCICapabilitiesDeriveLimits(
    _In_ SDHCIController_t* controller)
{
    const SDHCICapabilities_t* capabilities = &controller->Capabilities;
    SDHostLimits_t*            limits = &controller->Host.Limits;
    bool                       sdUhs;
    oserr_t                    status;

    status = __DeriveClockLimits(controller);
    if (status != OS_EOK) {
        return status;
    }

    limits->BusWidths = capabilities->BusWidths | SD_HOST_BUS_WIDTH_1;
    sdUhs = __AllowsSdUhs(controller);
    limits->Timings = __DeriveTimings(controller, sdUhs);
    limits->TuningTimings = __DeriveTuningTimings(capabilities, limits->Timings);
    __LogRetuning(controller, limits);

    // The power-on voltage from the board hooks, and 1.8 V too on a slot
    // whose lines an SD card may switch.
    limits->SignalVoltages = SDBusSignalBit(capabilities->Signal);
    if (sdUhs) {
        limits->SignalVoltages |= SD_HOST_SIGNAL_180;
        __LogSdUhs(controller, limits);
    }
    limits->SupplyVoltages = SDHCI_OCR_330;
    limits->MaximumBlockSize = capabilities->MaximumBlockSize;
    limits->MaximumBlockCount = SDHCI_BLOCK_COUNT_MAXIMUM;
    limits->Flags = capabilities->HostFlags;

    // Without card detect the engine cannot read the write protect switch.
    if ((controller->BoardValues.Flags & SDHCI_BOARD_CARD_DETECT) == 0) {
        limits->Flags &= ~SD_HOST_FLAG_WRITE_PROTECT;
    }
    return OS_EOK;
}
