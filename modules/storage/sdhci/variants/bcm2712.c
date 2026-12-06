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
 * BCM2712 SDHCI controller variant. The registers it changes and why are
 * described in bcm2712.h.
 *
 * Logging: each failure is logged once here, with the device ID and the
 * register. Writes to the host window go through the engine's SDHCIWrite
 * functions, which log a failed write themselves.
 */

#define __TRACE
#include <ddk/utils.h>

#include "../access.h"
#include "../controller.h"
#include "../registers.h"
#include "bcm2712.h"
#include "standard.h"

#define __HZ_PER_MHZ 1000000U

/**
 * What RestoreConfiguration does with the card detect test bits of
 * SDIO_CFG_CTRL, decided from the slot's board values.
 */
enum __PresenceRule {
    // No working detect line, or a soldered device: the host must always
    // see a card.
    __PresenceForced,
    // The detect line goes to the host: its own pin decides.
    __PresenceFromPin,
    // A GPIO line detects the card: the register keeps what firmware set.
    __PresenceUnchanged
};

static uint32_t
__ReadConfig(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    return (uint32_t)DeviceIoRead(&controller->ConfigRegisters, offset, sizeof(uint32_t));
}

static oserr_t
__WriteConfig(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint32_t           value)
{
    oserr_t status;

    status = DeviceIoWrite(&controller->ConfigRegisters, offset, value, sizeof(uint32_t));
    if (status != OS_EOK) {
        ERROR("SDHCI %u: write of 0x%08x to config register 0x%02x failed: %u",
            controller->Device->Id, value, offset, status);
    }
    return status;
}

static oserr_t
__SelectDelayLineClock(
    _In_ SDHCIController_t* controller)
{
    uint32_t previous;
    uint32_t value;
    oserr_t  status;

    // Linux selects the delay line clock when the host may use a fast MMC
    // timing: its hsemmc_mask covers HS200 and HS400, and its comment names
    // the timings that need tuning. Of these the engine has HS200 and HS400
    // with enhanced strobe, and either board flag selects it. Without one of
    // them the register keeps what firmware set, as in Linux.
    if ((controller->BoardValues.Flags & (SDHCI_BOARD_MMC_HS200 | SDHCI_BOARD_MMC_HS400_ES)) == 0) {
        return OS_EOK;
    }

    previous = __ReadConfig(controller, SDHCI_BCM2712_CFG_MAX_50MHZ_MODE);
    value = previous & ~SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_ENABLE;
    value |= SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_STRAP_OVERRIDE;
    status = __WriteConfig(controller, SDHCI_BCM2712_CFG_MAX_50MHZ_MODE, value);
    if (status != OS_EOK) {
        return status;
    }

    TRACE("SDHCI %u: delay line clock selected for HS200 or HS400, SDIO_CFG_MAX_50MHZ_MODE 0x%08x (was 0x%08x)",
        controller->Device->Id, value, previous);
    return OS_EOK;
}

static enum __PresenceRule
__ChoosePresenceRule(
    _In_ const SDHCIBoardValues_t* values)
{
    if (!values->Removable || (values->Flags & SDHCI_BOARD_BROKEN_CARD_DETECT) != 0) {
        return __PresenceForced;
    }
    if ((values->Flags & SDHCI_BOARD_CARD_DETECT) != 0) {
        return __PresenceFromPin;
    }
    return __PresenceUnchanged;
}

static oserr_t
__ApplyPresence(
    _In_ SDHCIController_t* controller)
{
    enum __PresenceRule rule = __ChoosePresenceRule(&controller->BoardValues);
    uint32_t            value;

    if (rule == __PresenceUnchanged) {
        return OS_EOK;
    }

    // Forced presence: test enable set, test level clear (the detect signal
    // is active low). From the pin: test enable clear, and the level is
    // cleared too so a later forced presence starts from a known value.
    value = __ReadConfig(controller, SDHCI_BCM2712_CFG_CTRL);
    value &= ~(SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_EN | SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_LEV);
    if (rule == __PresenceForced) {
        value |= SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_EN;
    }
    return __WriteConfig(controller, SDHCI_BCM2712_CFG_CTRL, value);
}

static oserr_t
__WriteQueueCapability(
    _In_ SDHCIController_t* controller)
{
    uint32_t frequencyMhz = controller->Capabilities.BaseClockHz / __HZ_PER_MHZ;

    // Linux writes at least 1 MHz. The field has 10 bits, which no base clock
    // the capability register can report exceeds, so a larger input clock is
    // capped with a warning.
    if (frequencyMhz == 0) {
        frequencyMhz = 1;
    }
    if (frequencyMhz > SDHCI_BCM2712_CQ_FREQUENCY_MASK) {
        WARNING("SDHCI %u: base clock of %u MHz does not fit the command queueing capability, using %u MHz",
            controller->Device->Id, frequencyMhz, SDHCI_BCM2712_CQ_FREQUENCY_MASK);
        frequencyMhz = SDHCI_BCM2712_CQ_FREQUENCY_MASK;
    }
    return __WriteConfig(
        controller,
        SDHCI_BCM2712_CFG_CQ_CAPABILITY,
        (SDHCI_BCM2712_CQ_UNIT_1MHZ << SDHCI_BCM2712_CQ_UNIT_SHIFT) | frequencyMhz
    );
}

static oserr_t
__SwitchQueueingOff(
    _In_ SDHCIController_t* controller)
{
    uint32_t configuration;
    oserr_t  status;

    // The engine runs every command itself. A command queueing engine that
    // firmware left on would take commands away from it.
    configuration = SDHCIRead32(controller, SDHCI_BCM2712_CQHCI_CFG);
    if ((configuration & SDHCI_BCM2712_CQHCI_ENABLE) == 0) {
        return OS_EOK;
    }

    WARNING("SDHCI %u: command queueing engine was left on (CQHCI_CFG 0x%08x), switching it off",
        controller->Device->Id, configuration);
    status = SDHCIWrite32(controller, SDHCI_BCM2712_CQHCI_CFG, configuration & ~SDHCI_BCM2712_CQHCI_ENABLE);
    if (status != OS_EOK) {
        return status;
    }

    configuration = SDHCIRead32(controller, SDHCI_BCM2712_CQHCI_CFG);
    if ((configuration & SDHCI_BCM2712_CQHCI_ENABLE) != 0) {
        ERROR("SDHCI %u: command queueing engine stays on (CQHCI_CFG 0x%08x)",
            controller->Device->Id, configuration);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

static oserr_t
__RestoreConfiguration(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // A full reset does not clear the config block. It is still written
    // again after each one, so every reset leaves the host in the same known
    // state. The first three steps follow the order of Linux's
    // sdhci_brcmstb_cfginit_2712. The command queueing check comes last.
    status = __SelectDelayLineClock(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __ApplyPresence(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteQueueCapability(controller);
    if (status != OS_EOK) {
        return status;
    }
    return __SwitchQueueingOff(controller);
}

// Whether the pins take the MMC selection for these bus settings. Linux's
// sdhci_bcm2712_set_clock selects MMC for the MMC timings high speed, DDR52,
// HS200 and HS400. The driver has high speed, HS200 and HS400 with enhanced
// strobe of these. A later MMC timing is one more case in the switch. An SD
// card keeps the SD selection at every timing.
static bool
__UsesMmcPins(
    _In_ const SDBusSettings_t* settings)
{
    if (settings->Device != SDBusDeviceMmc) {
        return false;
    }
    switch (settings->Timing) {
        case SDBusTimingHighSpeed:
        case SDBusTimingMmcHs200:
        case SDBusTimingMmcHs400Es:
            return true;
        default:
            return false;
    }
}

static oserr_t
__SelectPins(
    _In_ SDHCIController_t*     controller,
    _In_ const SDBusSettings_t* settings)
{
    uint32_t value;

    value = __ReadConfig(controller, SDHCI_BCM2712_CFG_PIN_SEL);
    value &= ~SDHCI_BCM2712_CFG_PIN_SEL_MASK;
    if (__UsesMmcPins(settings)) {
        value |= SDHCI_BCM2712_CFG_PIN_SEL_MMC;
    } else {
        value |= SDHCI_BCM2712_CFG_PIN_SEL_SD;
    }
    return __WriteConfig(controller, SDHCI_BCM2712_CFG_PIN_SEL, value);
}

static oserr_t
__SelectStrobeSampling(
    _In_ SDHCIController_t*     controller,
    _In_ const SDBusSettings_t* settings)
{
    uint32_t previous;
    uint32_t value;
    oserr_t  status;

    // The strobe bit is set at HS400 with enhanced strobe and cleared at
    // every other timing, as sdhci_brcmstb_hs400es does with
    // ios->enhanced_strobe. The register is written only when the bit
    // changes, so a board that never runs this timing sees no write to it.
    // The read shows what the host holds now. A full reset clears the
    // register, so the restore after a reset finds the bit clear and sets it
    // again for the kept settings.
    previous = SDHCIRead32(controller, SDHCI_BCM2712_VENDOR);
    value = previous & ~SDHCI_BCM2712_VENDOR_ENHANCED_STROBE;
    if (settings->Timing == SDBusTimingMmcHs400Es) {
        value |= SDHCI_BCM2712_VENDOR_ENHANCED_STROBE;
    }
    if (value == previous) {
        return OS_EOK;
    }

    // SDHCIWrite32 logs a failed write itself.
    status = SDHCIWrite32(controller, SDHCI_BCM2712_VENDOR, value);
    if (status != OS_EOK) {
        return status;
    }
    TRACE("SDHCI %u: strobe sampling %s, SDHCI_VENDOR 0x%08x (was 0x%08x)",
        controller->Device->Id, (value & SDHCI_BCM2712_VENDOR_ENHANCED_STROBE) != 0 ? "on" : "off",
        value, previous);
    return OS_EOK;
}

static oserr_t
__InterpretCapabilities(
    _In_  SDHCIController_t*            controller,
    _In_  const SDHCIRawCapabilities_t* raw,
    _Out_ SDHCICapabilities_t*          capabilitiesOut)
{
    oserr_t status;

    status = SDHCIStandardDecodeCapabilities(controller, raw, capabilitiesOut);
    if (status != OS_EOK) {
        return status;
    }

    // No SD UHS-I timing on this host yet (see bcm2712.h). Linux takes them
    // from the device tree here and ignores the capability register. HS200
    // keeps the SDR104 bit, as the standard decoder lists HS200 from the
    // register word itself.
    capabilitiesOut->Timings &= ~SD_HOST_TIMINGS_SD_UHS;
    capabilitiesOut->Sdr50NeedsTuning = false;
    return OS_EOK;
}

static oserr_t
__ConfigureBus(
    _In_ SDHCIController_t*     controller,
    _In_ const SDBusSettings_t* settings)
{
    oserr_t status;

    // The engine stopped the card clock before this, as Linux's
    // sdhci_bcm2712_set_clock does before it changes the pin selection. The
    // pins come first and the strobe sampling second, the order in which
    // Linux calls set_clock and then the hs400_enhanced_strobe hook. Linux
    // sets the strobe bit with the card clock already running again. Here
    // the clock is still stopped (see bcm2712.h).
    status = __SelectPins(controller, settings);
    if (status != OS_EOK) {
        return status;
    }
    return __SelectStrobeSampling(controller, settings);
}

const SDHCIVariant_t g_sdhciBcm2712Variant = {
    .Name = "bcm2712",
    .Flags = SDHCI_VARIANT_CONFIG_REGISTERS | SDHCI_VARIANT_ENHANCED_STROBE,
    .ContextSize = 0,
    .RegisterWindowSize = SDHCI_BCM2712_REGISTER_WINDOW_SIZE,
    .ConfigWindowSize = SDHCI_BCM2712_CONFIG_WINDOW_SIZE,
    .Read8 = SDHCIStandardRead8,
    .Read16 = SDHCIStandardRead16,
    .Read32 = SDHCIStandardRead32,
    .Write8 = SDHCIStandardWrite8,
    .Write16 = SDHCIStandardWrite16,
    .Write32 = SDHCIStandardWrite32,
    .WriteDelayUs = SDHCIStandardWriteDelayUs,
    .InterpretCapabilities = __InterpretCapabilities,
    .RestoreConfiguration = __RestoreConfiguration,
    .ConfigureBus = __ConfigureBus
};
