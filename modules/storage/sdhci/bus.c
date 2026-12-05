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
 * SDHCI engine, the bus: the card clock divider, card power and signaling
 * voltage, host control 1 and 2, bus settings, the full software reset with
 * the restore that follows it, and the reset of the CMD and DAT lines. See
 * bus.h.
 *
 * Recovery after the death of the driver process is not handled here. It
 * would need a way outside this process, in the bus driver and the DMA layer,
 * to stop the host and prove that it stopped before the memory is reused. No
 * such way exists.
 *
 * Logging: each failure is logged once, where it is detected, with the device
 * ID and the step that failed. Callers propagate the error without logging it
 * again.
 */

#define __TRACE
#include <ddk/utils.h>

#include "access.h"
#include "bus.h"
#include "controller.h"
#include "event.h"
#include "interrupt.h"
#include "registers.h"

// The 10-bit divider value N is split over the clock control register: bits
// 7:0 of N go to bits 15:8 (SDHCI_CLOCK_DIVIDER_SHIFT) and bits 9:8 of N go
// to bits 7:6 (SDHCI_CLOCK_DIVIDER_HIGH_SHIFT). __DIVIDER_LOW_BIT_COUNT is
// the number of bits in the first part, so N shifted right by it gives the
// second part.
#define __DIVIDER_LOW_MASK      0xFFU
#define __DIVIDER_LOW_BIT_COUNT 8U
#define __DIVIDER_HIGH_MASK     0x3U

// Present state bits that show the host still moves data. DAT line active
// is left out on purpose: it also follows a card that holds DAT0 low while it
// programs a block, which does not involve the host's DMA engine.
#define __TRANSFER_ACTIVE (SDHCI_PRESENT_READ_ACTIVE | SDHCI_PRESENT_WRITE_ACTIVE)

static uint16_t
__DividerBitsV3(
    _In_ uint32_t divisor)
{
    uint32_t divider = divisor / 2U;

    // Divisor 1 is encoded as N = 0, every other divisor as N = divisor / 2.
    return (uint16_t)(((divider & __DIVIDER_LOW_MASK) << SDHCI_CLOCK_DIVIDER_SHIFT) |
        (((divider >> __DIVIDER_LOW_BIT_COUNT) & __DIVIDER_HIGH_MASK) << SDHCI_CLOCK_DIVIDER_HIGH_SHIFT));
}

oserr_t
SDHCIBusSelectClock(
    _In_  uint8_t              specVersion,
    _In_  uint32_t             baseClockHz,
    _In_  uint32_t             requestedHz,
    _Out_ SDHCIClockSetting_t* settingOut)
{
    uint64_t divisor;

    if (settingOut == NULL || baseClockHz == 0 || requestedHz == 0) {
        return OS_EINVALPARAMS;
    }

    if (specVersion >= SDHCI_SPEC_300) {
        // Smallest divisor whose result does not exceed the request, rounded
        // up to the next even number because the 10-bit mode only divides by
        // 1 or by 2 * N.
        divisor = ((uint64_t)baseClockHz + requestedHz - 1U) / requestedHz;
        if (divisor > 1U && (divisor & 1U) != 0) {
            divisor++;
        }
        if (divisor > SDHCI_CLOCK_DIVIDER_MAXIMUM_V3) {
            return OS_ENOTSUPPORTED;
        }
        settingOut->ControlBits = __DividerBitsV3((uint32_t)divisor);
    } else {
        // The 8-bit field takes powers of two only. The field value is half
        // the divisor, and zero selects the base clock itself.
        divisor = 1U;
        while ((uint64_t)requestedHz * divisor < baseClockHz) {
            divisor <<= 1U;
        }
        if (divisor > SDHCI_CLOCK_DIVIDER_MAXIMUM_V2) {
            return OS_ENOTSUPPORTED;
        }
        settingOut->ControlBits = (uint16_t)((divisor >> 1U) << SDHCI_CLOCK_DIVIDER_SHIFT);
    }

    settingOut->Divisor = (uint32_t)divisor;
    settingOut->ClockHz = (uint32_t)(baseClockHz / divisor);
    return OS_EOK;
}

const char*
SDHCIBusSignalText(
    _In_ enum SDBusSignal signal)
{
    switch (signal) {
        case SDBusSignal330: return "3.3 V";
        case SDBusSignal180: return "1.8 V";
        default: return "unknown voltage";
    }
}

static oserr_t
__SelectBusVoltage(
    _In_  SDHCIController_t* controller,
    _Out_ uint8_t*           voltageOut)
{
    // The card supply voltage in the power control register. Cards are
    // supplied at 3.3 V, the only supply voltage in scope, whatever voltage
    // the lines signal at (host control 2). So only the capability register
    // decides, and the signaling voltage plays no part here.
    if ((controller->Capabilities.Voltages & SDHCI_CAPS_VOLTAGE_330) != 0) {
        *voltageOut = SDHCI_POWER_VOLTAGE_330;
        return OS_EOK;
    }
    return OS_ENOTSUPPORTED;
}

static oserr_t
__WritePowerOn(
    _In_ SDHCIController_t* controller)
{
    uint8_t voltage;
    oserr_t status;

    // Setup refuses a host without 3.3 V card supply, and SetBus checks it
    // again. This covers the restore after a full reset with the same words
    // and level.
    status = __SelectBusVoltage(controller, &voltage);
    if (status != OS_EOK) {
        WARNING("SDHCI %u: the host cannot supply the card at 3.3 V", controller->Device->Id);
        return status;
    }

    // The voltage must be selected in its own write before bus power is set.
    status = SDHCIWrite8(controller, SDHCI_POWER_CONTROL, voltage);
    if (status != OS_EOK) {
        return status;
    }
    return SDHCIWrite8(controller, SDHCI_POWER_CONTROL, voltage | SDHCI_POWER_BUS_ON);
}

static uint16_t
__BusSpeedMode(
    _In_ enum SDBusTiming timing)
{
    // The UHS field of host control 2 for a timing, with the values of
    // Linux's sdhci_set_uhs_signaling. HS200 uses the SDR104 mode, and HS400
    // with enhanced strobe the HS400 mode (SDHCI_HOST_CONTROL2_UHS_HS400).
    // Default and high speed timing use zero (SDR12): sdhci_set_uhs_signaling
    // has no case for MMC or SD high speed, so it leaves the field clear.
    //
    // The values follow Linux on purpose, also for high speed, where Linux
    // writes SDR25 for other BRCMSTB hosts (sdhci_brcmstb_set_uhs_signaling)
    // and zero for the BCM2712, whose ops use sdhci_set_uhs_signaling. The
    // BCM2712 host checks the mode together with its clock divisor and its
    // pin selection. The comment in Linux's sdhci_bcm2712_hs400_downgrade
    // says that its PHY "parses and validates the uhs_mode, divisor, pin_sel,
    // and sampling clock select", and does not take a new configuration with
    // high speed timing above 52 MHz. The values of Linux are the ones known
    // to pass that check.
    switch (timing) {
        case SDBusTimingMmcHs200:   return SDHCI_HOST_CONTROL2_UHS_SDR104;
        case SDBusTimingMmcHs400Es: return SDHCI_HOST_CONTROL2_UHS_HS400;
        default:                    return SDHCI_HOST_CONTROL2_UHS_SDR12;
    }
}

static oserr_t
__WriteHostControl2(
    _In_ SDHCIController_t* controller,
    _In_ enum SDBusTiming   timing)
{
    uint16_t value;
    uint16_t readBack;
    oserr_t  status;

    // Run the version 2/3 programming model: no preset values, no version 4
    // register layout or 64-bit version 4 addressing, no CMD23 and no
    // asynchronous interrupt. The bits that may be set are the 1.8 V
    // signaling enable, when the slot signals at 1.8 V, and the bus speed
    // mode of the timing. The two tuning bits are never written here, so
    // every write drops the tuning result (see SDDataTuning in host.h).
    // Before version 3 the register does not exist, and setup refuses 1.8 V,
    // HS200 and HS400 with enhanced strobe there
    // (SDHCICapabilitiesSelectSignal, the SDR104 bit and
    // SDHCICapabilitiesDeriveLimits).
    if (controller->Capabilities.SpecVersion < SDHCI_SPEC_300) {
        return OS_EOK;
    }

    value = __BusSpeedMode(timing);
    if (controller->Bus.Signal == SDBusSignal180) {
        value |= SDHCI_HOST_CONTROL2_1V8_ENABLE;
    }

    status = SDHCIWrite16(controller, SDHCI_HOST_CONTROL2, value);
    if (status != OS_EOK) {
        return status;
    }

    if (controller->Bus.Signal != SDBusSignal180) {
        return OS_EOK;
    }

    // As Linux's sdhci_start_signal_voltage_switch does for 1.8 V: the
    // supply was set first, then the bit, and the bit must read back set. A
    // host that cannot signal at 1.8 V leaves it clear. The I/O supply
    // waited out its own settling time when the board hook set it, so there
    // is no extra wait here.
    readBack = SDHCIRead16(controller, SDHCI_HOST_CONTROL2);
    if ((readBack & SDHCI_HOST_CONTROL2_1V8_ENABLE) == 0) {
        ERROR("SDHCI %u: 1.8 V signaling enable did not stay set in host control 2 (0x%04x)",
            controller->Device->Id, readBack);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

static oserr_t
__SetSignalVoltage(
    _In_ SDHCIController_t*     controller,
    _In_ const SDBusSettings_t* settings)
{
    enum SDBusSignal signal = SDBusSignal330;
    oserr_t          status;

    // The board hook selects the slot's I/O supply again, as it may have
    // changed while the card was off. Board hooks without this one always
    // signal at 3.3 V, as on a PCI host. The hook logs its own failure
    // (board.h).
    if (controller->Board->SelectSignalVoltage != NULL) {
        status = controller->Board->SelectSignalVoltage(controller, &signal);
        if (status != OS_EOK) {
            return status;
        }
    }

    // SetBus accepted settings->Signal because the limits list it, and they
    // list only the voltage the hook gave during setup. Another answer now
    // breaks the board contract (board.h). The card supply is still off, so
    // refusing here never powers a card whose lines run at the wrong level.
    if (signal != settings->Signal) {
        ERROR("SDHCI %u: the %s slot now signals at %s, the bus settings ask for %s",
            controller->Device->Id, controller->Board->Name, SDHCIBusSignalText(signal),
            SDHCIBusSignalText(settings->Signal));
        return OS_EDEVFAULT;
    }
    controller->Bus.Signal = signal;
    return OS_EOK;
}

static bool
__BusPowerIsOn(
    _In_ SDHCIController_t* controller)
{
    uint8_t value;

    value = SDHCIRead8(controller, SDHCI_POWER_CONTROL);
    return (value & SDHCI_POWER_BUS_ON) != 0 &&
        (value & SDHCI_POWER_VOLTAGE_MASK) == SDHCI_POWER_VOLTAGE_330;
}

static oserr_t
__SwitchPowerOn(
    _In_ SDHCIController_t*     controller,
    _In_ const SDBusSettings_t* settings)
{
    oserr_t status;

    // Selecting the voltage again would clear bus power for a moment, so a
    // bus that already has power at 3.3 V is left alone.
    if (__BusPowerIsOn(controller)) {
        return OS_EOK;
    }

    // On the boards external regulators feed the card's I/O lines and the
    // card, and both must be on before the host drives the bus. The stage bit
    // is set first, so teardown also switches off a supply that came on
    // before the call failed.
    controller->Stages |= SDHCI_STAGE_CARD_SUPPLY;

    // The signaling voltage comes first, then the matching bit in host
    // control 2, and only then the card supply. The card never sees its
    // supply while the lines run at another level. At 3.3 V host control 2
    // still holds the zero the last full reset wrote, and nothing else
    // changes it, so it is only written for 1.8 V.
    status = __SetSignalVoltage(controller, settings);
    if (status != OS_EOK) {
        return status;
    }
    if (controller->Bus.Signal == SDBusSignal180) {
        status = __WriteHostControl2(controller, settings->Timing);
        if (status != OS_EOK) {
            return status;
        }
    }

    // The hook logs its own failure (board.h).
    status = controller->Board->SetCardPower(controller, SDBusPowerOn);
    if (status != OS_EOK) {
        return status;
    }
    return __WritePowerOn(controller);
}

static oserr_t
__SwitchPowerOff(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    status = SDHCIWrite8(controller, SDHCI_POWER_CONTROL, 0);
    if (status != OS_EOK) {
        return status;
    }

    // The hook logs its own failure (board.h).
    controller->Stages |= SDHCI_STAGE_CARD_SUPPLY;
    return controller->Board->SetCardPower(controller, SDBusPowerOff);
}

static oserr_t
__WriteHostControl1(
    _In_ SDHCIController_t*     controller,
    _In_ const SDBusSettings_t* settings)
{
    uint8_t value;

    // Host control 1 also selects the DMA engine, so every write keeps the
    // ADMA2 format chosen during setup.
    value = controller->Dma.Format == SDHCIAdmaFormat64 ?
        SDHCI_HOST_CONTROL1_DMA_ADMA2_64 : SDHCI_HOST_CONTROL1_DMA_ADMA2_32;
    if (settings->Width == SDBusWidth8) {
        value |= SDHCI_HOST_CONTROL1_8BIT;
    } else if (settings->Width == SDBusWidth4) {
        value |= SDHCI_HOST_CONTROL1_4BIT;
    }

    // HS200 and HS400 with enhanced strobe set the high speed bit too.
    // Linux's sdhci_set_ios sets it for high speed and for every faster
    // timing, MMC_TIMING_MMC_HS400 included.
    switch (settings->Timing) {
        case SDBusTimingHighSpeed:
        case SDBusTimingMmcHs200:
        case SDBusTimingMmcHs400Es:
            value |= SDHCI_HOST_CONTROL1_HIGH_SPEED;
            break;
        default:
            break;
    }
    return SDHCIWrite8(controller, SDHCI_HOST_CONTROL1, value);
}

static oserr_t
__StopCardClock(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // Clearing the whole register stops the card clock and the internal
    // clock, so the divider can be changed safely afterwards.
    status = SDHCIWrite16(controller, SDHCI_CLOCK_CONTROL, 0);
    if (status != OS_EOK) {
        return status;
    }
    controller->Bus.CardClockHz = 0;
    return OS_EOK;
}

static oserr_t
__StartCardClock(
    _In_  SDHCIController_t* controller,
    _In_  uint32_t           requestedHz,
    _Out_ uint32_t*          clockHzOut)
{
    SDHCIClockSetting_t setting;
    uint32_t            highestHz = requestedHz;
    oserr_t             status;

    // SDBusSettings_t.ClockHz is the highest clock the card layer allows,
    // and the host selects the fastest rate within it (host.h). The host's
    // own limit applies on top: the default speed limit of a host without
    // high speed, the variant's limit and the board's "max-frequency" are
    // all part of Limits.MaximumClockHz.
    if (highestHz > controller->Host.Limits.MaximumClockHz) {
        highestHz = controller->Host.Limits.MaximumClockHz;
    }

    status = SDHCIBusSelectClock(
        controller->Capabilities.SpecVersion,
        controller->Capabilities.BaseClockHz,
        highestHz,
        &setting
    );
    if (status != OS_EOK) {
        ERROR("SDHCI %u: no divider for %u Hz from a %u Hz base clock",
            controller->Device->Id, highestHz, controller->Capabilities.BaseClockHz);
        return status;
    }

    // Start the internal clock with the new divider and wait until it is
    // stable. Only then may the clock reach the card.
    status = SDHCIWrite16(controller, SDHCI_CLOCK_CONTROL, setting.ControlBits | SDHCI_CLOCK_INTERNAL_ENABLE);
    if (status != OS_EOK) {
        return status;
    }

    status = SDHCIWaitRegister(
        controller,
        SDHCI_CLOCK_CONTROL,
        sizeof(uint16_t),
        SDHCI_CLOCK_INTERNAL_STABLE,
        SDHCI_CLOCK_INTERNAL_STABLE,
        SDHCI_CLOCK_STABLE_TIMEOUT_US
    );
    if (status != OS_EOK) {
        ERROR("SDHCI %u: internal clock not stable within %u us: %u",
            controller->Device->Id, SDHCI_CLOCK_STABLE_TIMEOUT_US, status);
        return status;
    }

    status = SDHCIWrite16(
        controller,
        SDHCI_CLOCK_CONTROL,
        setting.ControlBits | SDHCI_CLOCK_INTERNAL_ENABLE | SDHCI_CLOCK_CARD_ENABLE
    );
    if (status != OS_EOK) {
        return status;
    }
    controller->Bus.CardClockHz = setting.ClockHz;
    *clockHzOut = setting.ClockHz;
    return OS_EOK;
}

static uint32_t
__WidthBit(
    _In_ enum SDBusWidth width)
{
    switch (width) {
        case SDBusWidth1: return SD_HOST_BUS_WIDTH_1;
        case SDBusWidth4: return SD_HOST_BUS_WIDTH_4;
        case SDBusWidth8: return SD_HOST_BUS_WIDTH_8;
        default: return 0;
    }
}

static oserr_t
__ValidateBusSettings(
    _In_ SDHCIController_t*     controller,
    _In_ const SDBusSettings_t* settings)
{
    const SDHostLimits_t* limits = &controller->Host.Limits;
    uint8_t               voltage;

    if (settings->ClockHz != 0 && settings->ClockHz < limits->MinimumClockHz) {
        WARNING("SDHCI %u: card clock %u Hz is below the minimum of %u Hz",
            controller->Device->Id, settings->ClockHz, limits->MinimumClockHz);
        return OS_ENOTSUPPORTED;
    }

    if ((limits->BusWidths & __WidthBit(settings->Width)) == 0) {
        WARNING("SDHCI %u: bus width %u is not supported (widths 0x%x)",
            controller->Device->Id, settings->Width, limits->BusWidths);
        return OS_ENOTSUPPORTED;
    }

    if ((limits->Timings & SDBusTimingBit(settings->Timing)) == 0) {
        WARNING("SDHCI %u: bus timing %u is not supported (timings 0x%x)",
            controller->Device->Id, settings->Timing, limits->Timings);
        return OS_ENOTSUPPORTED;
    }

    if ((limits->SignalVoltages & SDBusSignalBit(settings->Signal)) == 0) {
        WARNING("SDHCI %u: signaling voltage %u is not supported (voltages 0x%x)",
            controller->Device->Id, settings->Signal, limits->SignalVoltages);
        return OS_ENOTSUPPORTED;
    }

    // HS400 with enhanced strobe exists only on eight lines at 1.8 V
    // (SDBusTimingMmcHs400Es in host.h).
    if (settings->Timing == SDBusTimingMmcHs400Es &&
        (settings->Width != SDBusWidth8 || settings->Signal != SDBusSignal180)) {
        WARNING("SDHCI %u: HS400 with enhanced strobe needs eight lines at 1.8 V, not width %u at %s",
            controller->Device->Id, settings->Width, SDHCIBusSignalText(settings->Signal));
        return OS_ENOTSUPPORTED;
    }

    if (settings->Power != SDBusPowerOff && settings->Power != SDBusPowerOn) {
        WARNING("SDHCI %u: bus power value %u is not valid", controller->Device->Id, settings->Power);
        return OS_ENOTSUPPORTED;
    }

    if (settings->Device != SDBusDeviceSd && settings->Device != SDBusDeviceMmc) {
        WARNING("SDHCI %u: bus device kind %u is not valid", controller->Device->Id, settings->Device);
        return OS_ENOTSUPPORTED;
    }

    if (settings->Power == SDBusPowerOn && __SelectBusVoltage(controller, &voltage) != OS_EOK) {
        WARNING("SDHCI %u: the host cannot supply the card at 3.3 V", controller->Device->Id);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static oserr_t
__ApplyBusSettings(
    _In_  SDHCIController_t*     controller,
    _In_  const SDBusSettings_t* settings,
    _Out_ uint32_t*              clockHzOut)
{
    oserr_t status;

    // The new clock may need a write delay, and then the fast handler must
    // not write registers any more. Signals are off between requests, so
    // this normally writes nothing, but the rule stays true here even if a
    // later change keeps them on.
    status = SDHCIInterruptDisarm(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The card clock is stopped first, so the card never sees a clock while
    // its supply, width or timing changes. It starts again last, at the new
    // rate.
    status = __StopCardClock(controller);
    if (status != OS_EOK) {
        return status;
    }

    if (settings->Power == SDBusPowerOn) {
        status = __SwitchPowerOn(controller, settings);
    } else {
        status = __SwitchPowerOff(controller);
    }
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteHostControl1(controller, settings);
    if (status != OS_EOK) {
        return status;
    }

    // At 1.8 V host control 2 carries the bus speed mode of the new timing,
    // so it is written in every call, while the card clock is stopped. The
    // write also drops the tuning result. At a power on this is the second
    // write of the same value. The first had to come before the card supply.
    // At 3.3 V the mode is always zero, because only default and high speed
    // timing run there, and the register is left alone. The BCM2711 host of
    // the Raspberry Pi 4 needs a wait after every register write at low
    // clocks, and nothing at 3.3 V needs this one.
    if (controller->Bus.Signal == SDBusSignal180) {
        status = __WriteHostControl2(controller, settings->Timing);
        if (status != OS_EOK) {
            return status;
        }
    }

    // The card clock is stopped here, and the new one starts after this. A
    // variant that selects pins, clock sources or strobe sampling by timing
    // does it now. The hook logs its own failure (variant.h).
    status = controller->Variant->ConfigureBus(controller, settings);
    if (status != OS_EOK) {
        return status;
    }

    *clockHzOut = 0;
    if (settings->ClockHz == 0) {
        return OS_EOK;
    }
    return __StartCardClock(controller, settings->ClockHz, clockHzOut);
}

oserr_t
SDHCIBusSet(
    _In_  SDHCIController_t*     controller,
    _In_  const SDBusSettings_t* settings,
    _Out_ uint32_t*              clockHzOut)
{
    uint32_t clockHz;
    oserr_t  status;

    if (controller == NULL || settings == NULL || clockHzOut == NULL ||
        (controller->Stages & SDHCI_STAGE_CONFIGURED) == 0) {
        return OS_EINVALPARAMS;
    }
    
    if (controller->Request.Active != NULL) {
        WARNING("SDHCI %u: bus settings refused while a request is accepted", controller->Device->Id);
        return OS_EBUSY;
    }

    if (SDHCIEventHostFailed(controller)) {
        WARNING("SDHCI %u: bus settings refused, the controller has failed", controller->Device->Id);
        return OS_EDEVFAULT;
    }

    // Check everything before the first register write, so a refused set
    // leaves the bus as it was.
    status = __ValidateBusSettings(controller, settings);
    if (status != OS_EOK) {
        return status;
    }

    status = __ApplyBusSettings(controller, settings, &clockHz);
    if (status != OS_EOK) {
        return status;
    }

    controller->Bus.Settings = *settings;
    *clockHzOut = clockHz;
    TRACE("SDHCI %u: bus clock %u Hz (asked %u), width %u, timing %u, power %u, signal %s, write delay %u us",
        controller->Device->Id, clockHz, settings->ClockHz, settings->Width, settings->Timing,
        settings->Power, SDHCIBusSignalText(settings->Signal),
        controller->Variant->WriteDelayUs(controller, clockHz));
    return OS_EOK;
}

static oserr_t
__RestoreBusSettings(
    _In_ SDHCIController_t* controller)
{
    const SDBusSettings_t* settings = &controller->Bus.Settings;
    uint32_t               clockHz;
    oserr_t                status;

    // The reset cleared power control, host control 1 and clock control.
    // Only the registers are restored. The platform card supply is outside
    // the host and was not changed by the reset.
    if (settings->Power == SDBusPowerOn) {
        status = __WritePowerOn(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __WriteHostControl1(controller, settings);
    if (status != OS_EOK) {
        return status;
    }

    // The hook logs its own failure (variant.h).
    status = controller->Variant->ConfigureBus(controller, settings);
    if (status != OS_EOK) {
        return status;
    }

    if (settings->ClockHz == 0) {
        return OS_EOK;
    }
    return __StartCardClock(controller, settings->ClockHz, &clockHz);
}

oserr_t
SDHCIBusResetHost(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    status = SDHCIWrite8(controller, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL);
    if (status != OS_EOK) {
        return status;
    }

    // A full reset stops the card clock at once.
    controller->Bus.CardClockHz = 0;
    status = SDHCIWaitRegister(
        controller,
        SDHCI_SOFTWARE_RESET,
        sizeof(uint8_t),
        SDHCI_RESET_ALL,
        0,
        SDHCI_RESET_TIMEOUT_US
    );
    if (status != OS_EOK) {
        ERROR("SDHCI %u: full reset did not finish within %u us: %u",
            controller->Device->Id, SDHCI_RESET_TIMEOUT_US, status);
    }
    return status;
}

static oserr_t
__RestoreAfterReset(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // The reset cleared host control 2. The signaling voltage the board hooks
    // reported at card power on (Bus.Signal) is kept, and its bit goes back
    // before anything else, with the bus speed mode of the last bus
    // settings. The tuning bits stay clear: a reset drops the tuning result.
    status = __WriteHostControl2(controller, controller->Bus.Settings.Timing);
    if (status != OS_EOK) {
        return status;
    }

    // The hook logs its own failure (variant.h).
    status = controller->Variant->RestoreConfiguration(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = SDHCIInterruptRestore(controller);
    if (status != OS_EOK) {
        return status;
    }
    return __RestoreBusSettings(controller);
}

oserr_t
SDHCIBusResetAndRestore(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // A failed reset or restore leaves the host in an unknown state, and it
    // may still access memory. It is marked failed and keeps its DMA memory.
    status = SDHCIBusResetHost(controller);
    if (status != OS_EOK) {
        SDHCIEventMarkFailed(controller, "the full reset failed", status);
        return status;
    }

    status = __RestoreAfterReset(controller);
    if (status != OS_EOK) {
        SDHCIEventMarkFailed(controller, "the restore after a full reset failed", status);
        return status;
    }
    SDHCIEventMarkWorking(controller);

    // The reset cleared the status register, and the host latched no card
    // change while it ran.
    SDHCICardDetectRecheck(controller);
    return OS_EOK;
}

oserr_t
SDHCIBusReset(
    _In_ SDHCIController_t* controller)
{
    if (controller == NULL || (controller->Stages & SDHCI_STAGE_CONFIGURED) == 0) {
        return OS_EINVALPARAMS;
    }

    // A reset under a running request would end its DMA without a result.
    if (controller->Request.Active != NULL) {
        WARNING("SDHCI %u: reset refused while a request is accepted", controller->Device->Id);
        return OS_EBUSY;
    }
    return SDHCIBusResetAndRestore(controller);
}

oserr_t
SDHCIBusResetLines(
    _In_ SDHCIController_t* controller)
{
    uint32_t presentState;
    oserr_t  status;

    // Both lines are reset in one write. The DAT reset also stops the ADMA
    // engine and clears the host's data state.
    status = SDHCIWrite8(controller, SDHCI_SOFTWARE_RESET, SDHCI_RESET_COMMAND | SDHCI_RESET_DATA);
    if (status != OS_EOK) {
        return status;
    }

    status = SDHCIWaitRegister(
        controller,
        SDHCI_SOFTWARE_RESET,
        sizeof(uint8_t),
        SDHCI_RESET_COMMAND | SDHCI_RESET_DATA,
        0,
        SDHCI_RESET_TIMEOUT_US
    );
    if (status != OS_EOK) {
        ERROR("SDHCI %u: CMD and DAT line reset did not finish within %u us, the DMA engine may still run: %u",
            controller->Device->Id, SDHCI_RESET_TIMEOUT_US, status);
        return status;
    }

    presentState = SDHCIRead32(controller, SDHCI_PRESENT_STATE);
    if ((presentState & __TRANSFER_ACTIVE) != 0) {
        ERROR("SDHCI %u: a transfer is still active after the line reset (present state 0x%08x)",
            controller->Device->Id, presentState);
        return OS_EBUSY;
    }
    return OS_EOK;
}
