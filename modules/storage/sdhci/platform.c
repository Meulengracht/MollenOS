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
 * The board hooks of an SDHCI host that the device tree describes. The setup
 * order and the board hooks are described in platform.h.
 *
 * Logging: each failure is logged once here, with the device ID and the call
 * that failed. The engine propagates the error without logging it again.
 */

#define __TRACE
#include <ddk/devices/clock.h>
#include <ddk/devices/bus.h>
#include <ddk/devices/platform.h>
#include <ddk/devices/firmware_node.h>
#include <ddk/devices/supply.h>
#include <os/syslog.h>
#include <stdio.h>
#include <string.h>

#include "variants/bcm2711.h"
#include "variants/bcm2712.h"
#include "controller.h"
#include "platform.h"

// Room for "4294967295 Hz" or "none" and a terminating zero.
#define __FREQUENCY_TEXT_LENGTH 16U

/**
 * @brief One compatible the driver has a controller variant for.
 */
struct __PlatformMatch {
    const char*           Compatible;
    const SDHCIVariant_t* Variant;
};

// Compatibles the driver has a controller variant for. This table is the only
// place that picks a variant for a platform host. PCI hosts always get the
// standard variant, which SDHCIPciSetup (pci.c) names. The BCM2712 host of the
// Raspberry Pi 5 and the Compute Module 5 ("brcm,bcm2712-sdhci") has its
// quirks in variants/bcm2712.c. Its fallback "brcm,sdhci-brcmstb" must not be
// added: other BRCMSTB hosts need quirks that variant does not have.
static const struct __PlatformMatch g_platformMatches[] = {
    { "brcm,bcm2711-emmc2", &g_sdhciBcm2711Variant },
    { "brcm,bcm2712-sdhci", &g_sdhciBcm2712Variant }
};

// main.c tells a PCI host from a platform host by the descriptor length, as
// libddk does, so the two descriptors must never have the same size.
_Static_assert(sizeof(PlatformDevice_t) != sizeof(BusDevice_t),
    "platform and bus device descriptors must differ in size");

bool
SDHCIPlatformIsDevice(
    _In_ const Device_t* device)
{
    return device->Length == sizeof(PlatformDevice_t) && PlatformDeviceValidate((const PlatformDevice_t*)device);
}

const SDHCIVariant_t*
SDHCIPlatformFindVariant(
    _In_ const Device_t* device)
{
    const PlatformDevice_t* platform = (const PlatformDevice_t*)device;
    size_t                  offset = 0;
    size_t                  i;

    // PlatformDeviceValidate has checked that every entry ends inside the
    // list, so strlen stays inside it.
    while (offset < platform->CompatibleLength) {
        const char* compatible = platform->Compatibles + offset;
        for (i = 0; i < sizeof(g_platformMatches) / sizeof(g_platformMatches[0]); i++) {
            if (strcmp(compatible, g_platformMatches[i].Compatible) == 0) {
                return g_platformMatches[i].Variant;
            }
        }
        offset += strlen(compatible) + 1;
    }
    return NULL;
}

/////////////////////////////////////////////////////////////////////////////
// Board hooks. They run on the worker, or on the setup or teardown job while
// no worker loop runs (Threading in controller.h).

static SDHCIPlatform_t*
__Platform(
    _In_ SDHCIController_t* controller)
{
    return (SDHCIPlatform_t*)controller->BoardContext;
}

static oserr_t
__SelectRegisters(
    _In_  SDHCIController_t*            controller,
    _In_  const struct DeviceResources* resources,
    _Out_ DeviceIo_t*                   registersOut)
{
    SDHCIPlatform_t* platform = __Platform(controller);
    uint32_t         index = platform->HostRegister;

    // deviced lists the register ranges in "reg" order, so the position
    // ("reg-names" entry "host", or the first range) names the resource
    // directly.
    if (index >= resources->Count || index >= DEVICE_MAX_REGISTERS) {
        ERROR("SDHCI %u: host register range %u is not among the %u device resources",
            platform->Device->Id, index, resources->Count);
        return OS_ENOENT;
    }
    *registersOut = resources->Registers[index];
    TRACE("SDHCI %u: host registers are device resource %u", platform->Device->Id, index);
    return OS_EOK;
}

static oserr_t
__SelectConfigRegisters(
    _In_  SDHCIController_t*            controller,
    _In_  const struct DeviceResources* resources,
    _Out_ DeviceIo_t*                   registersOut)
{
    SDHCIPlatform_t* platform = __Platform(controller);
    uint32_t         index = platform->ConfigRegister;

    // The position comes from the "cfg" entry of "reg-names". A node without
    // it describes no config range.
    if (index == SDHCI_PLATFORM_REGISTER_NONE) {
        ERROR("SDHCI %u: the firmware node names no \"cfg\" register range", platform->Device->Id);
        return OS_ENOENT;
    }
    if (index >= resources->Count || index >= DEVICE_MAX_REGISTERS) {
        ERROR("SDHCI %u: config register range %u is not among the %u device resources",
            platform->Device->Id, index, resources->Count);
        return OS_ENOENT;
    }
    *registersOut = resources->Registers[index];
    TRACE("SDHCI %u: config registers are device resource %u", platform->Device->Id, index);
    return OS_EOK;
}

static oserr_t
__SelectInterruptSource(
    _In_ SDHCIController_t* controller,
    _In_ DeviceInterrupt_t* object)
{
    SDHCIPlatform_t* platform = __Platform(controller);
    oserr_t          status;

    // Source 0 is also the default after initialization, but it is selected
    // here so the choice is visible.
    status = DeviceInterruptSelectSource(object, SDHCI_PLATFORM_INTERRUPT_SOURCE);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: selecting firmware interrupt source %u failed: %u", platform->Device->Id,
            SDHCI_PLATFORM_INTERRUPT_SOURCE, status);
    }
    return status;
}

static oserr_t
__GetInputClock(
    _In_  SDHCIController_t* controller,
    _Out_ uint32_t*          clockHzOut)
{
    SDHCIPlatform_t* platform = __Platform(controller);
    uint64_t         rateHz = 0;
    oserr_t          status;

    // deviced asks the owner of the clock, for example the firmware driver
    // of a Raspberry Pi 4 through the clock route of its manifest.
    status = DeviceClockGetRate(platform->Device->Id, SDHCI_PLATFORM_INPUT_CLOCK, &rateHz);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: reading the rate of input clock %u failed: %u",
            platform->Device->Id, SDHCI_PLATFORM_INPUT_CLOCK, status);
        return status;
    }
    if (rateHz > UINT32_MAX) {
        ERROR("SDHCI %u: input clock rate %llu Hz does not fit the engine's 32-bit clock values",
            platform->Device->Id, (unsigned long long)rateHz);
        return OS_ENOTSUPPORTED;
    }
    *clockHzOut = (uint32_t)rateHz;
    return OS_EOK;
}

static bool
__HasSupply(
    _In_ const SDHCIPlatform_t* platform,
    _In_ uint32_t               supply)
{
    return (platform->Configuration.Supplies & supply) != 0;
}

// Whether the board allows MMC HS200: its node lists "mmc-hs200-1_8v", so
// the board is wired and qualified for HS200 at 1.8 V, and "no-1-8-v" does
// not rule out 1.8 V on the lines. The engine still needs the host's SDR104
// bit and a slot that signals at 1.8 V before it lists HS200
// (SDHCICapabilitiesDeriveLimits). "mmc-hs200-1_2v" is not used, because the
// engine has no 1.2 V signaling.
static bool
__BoardAllowsHs200(
    _In_ const SDFirmwareConfiguration_t* configuration)
{
    return (configuration->Timings & SD_FIRMWARE_TIMING_MMC_HS200_1V8) != 0 &&
           (configuration->Voltages & SD_FIRMWARE_SIGNAL_1V8) != 0;
}

// Whether the board allows MMC HS400 with enhanced strobe: its node lists
// "mmc-hs400-1_8v", so the board is wired and qualified for HS400 at 1.8 V,
// and "mmc-hs400-enhanced-strobe", so the host may sample with the device's
// strobe, and "no-1-8-v" does not rule out 1.8 V on the lines. Linux needs
// both properties too: mmc_select_card_type takes HS400 with enhanced strobe
// only with MMC_CAP2_HS400_ES, which "mmc-hs400-enhanced-strobe" sets, and
// with HS400 at 1.8 V. The engine still needs a variant with the strobe
// switch, eight lines and a slot that signals at 1.8 V before it lists the
// timing (SDHCICapabilitiesDeriveLimits). "mmc-hs400-1_2v" is not used,
// because the engine has no 1.2 V signaling.
static bool
__BoardAllowsHs400Es(
    _In_ const SDFirmwareConfiguration_t* configuration)
{
    return (configuration->Timings & SD_FIRMWARE_TIMING_MMC_HS400_1V8) != 0 &&
           (configuration->Timings & SD_FIRMWARE_TIMING_MMC_HS400_STROBE) != 0 &&
           (configuration->Voltages & SD_FIRMWARE_SIGNAL_1V8) != 0;
}

static oserr_t
__SetSignalSupply(
    _In_ SDHCIPlatform_t* platform,
    _In_ uint32_t         microvolts)
{
    oserr_t status;

    status = DeviceSupplySetVoltage(platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VQMMC, microvolts);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: selecting %u uV on %s failed: %u", platform->Device->Id,
            microvolts, SDHCI_PLATFORM_SUPPLY_VQMMC, status);
    }
    return status;
}

// Finds out whether "vqmmc" can also give 1.8 V, on a slot that has just
// chosen 3.3 V and whose board does not rule out 1.8 V. supply.h has no call
// that lists the voltages of a supply, so the supply is asked for 1.8 V and
// then for 3.3 V again. This runs once, during controller setup, before any
// card setup has started. This driver has not switched the card supply on
// yet, but a boot loader may have left it on, as the Raspberry Pi 4 firmware
// leaves its SD card powered. That is harmless: no command runs, and the
// lines only move to 1.8 V and back, which is what a voltage switch does to
// a powered card anyway. deviced waits out the regulator's settling time in
// each call (DeviceSupplySetVoltage in supply.h), so both requests end with
// a stable supply.
static oserr_t
__FindSignalSwitch(
    _In_ SDHCIPlatform_t* platform)
{
    oserr_t status;

    // OS_ENOTSUPPORTED means the regulator has no 1.8 V state, such as a
    // supply fixed at 3.3 V. deviced gives that code only from the regulator's
    // firmware description, never for a failed GPIO line. The supply has
    // not changed then.
    status = DeviceSupplySetVoltage(platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_1V8_UV);
    if (status == OS_ENOTSUPPORTED) {
        NOTICE("SDHCI %u: %s cannot give 1.8 V, the slot stays at 3.3 V", platform->Device->Id,
            SDHCI_PLATFORM_SUPPLY_VQMMC);
        return OS_EOK;
    }
    if (status != OS_EOK) {
        ERROR("SDHCI %u: selecting %u uV on %s failed: %u", platform->Device->Id,
            SDHCI_PLATFORM_SIGNAL_1V8_UV, SDHCI_PLATFORM_SUPPLY_VQMMC, status);
        return status;
    }

    // The slot must power up at 3.3 V, so a supply that does not go back
    // fails controller setup. __SetSignalSupply logs the failure.
    status = __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_3V3_UV);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("SDHCI %u: %s can also give 1.8 V, an SD card may switch the slot to 1.8 V", platform->Device->Id,
        SDHCI_PLATFORM_SUPPLY_VQMMC);
    platform->CanSwitchTo1V8 = true;
    return OS_EOK;
}

static oserr_t
__ChooseSignal(
    _In_ SDHCIPlatform_t* platform)
{
    oserr_t status;

    // 3.3 V first, as every SD card starts there. A fixed 1.8 V regulator
    // answers OS_ENOTSUPPORTED, and deviced gives that code only from the
    // regulator's firmware description, never for a failed GPIO line.
    status = DeviceSupplySetVoltage(platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_3V3_UV);
    if (status == OS_EOK) {
        NOTICE("SDHCI %u: %s gives 3.3 V, the slot signals at 3.3 V", platform->Device->Id,
            SDHCI_PLATFORM_SUPPLY_VQMMC);

        // A board with "no-1-8-v" keeps its lines at 3.3 V, so "vqmmc" is
        // not asked for 1.8 V. The "SD config" line already says so.
        if ((platform->Configuration.Voltages & SD_FIRMWARE_SIGNAL_1V8) != 0) {
            status = __FindSignalSwitch(platform);
            if (status != OS_EOK) {
                return status;
            }
        }
        platform->Signal = SDHCIPlatformSignal3V3;
        return OS_EOK;
    }
    if (status != OS_ENOTSUPPORTED) {
        ERROR("SDHCI %u: selecting %u uV on %s failed: %u", platform->Device->Id,
            SDHCI_PLATFORM_SIGNAL_3V3_UV, SDHCI_PLATFORM_SUPPLY_VQMMC, status);
        return status;
    }
    if ((platform->Configuration.Voltages & SD_FIRMWARE_SIGNAL_1V8) == 0) {
        ERROR("SDHCI %u: %s cannot give 3.3 V and the board rules out 1.8 V (\"no-1-8-v\")",
            platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VQMMC);
        return status;
    }

    // A board whose I/O supply is fixed at 1.8 V. There is no switch from
    // 3.3 V, so an SD card cannot answer here, and an eMMC device can.
    status = __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_1V8_UV);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("SDHCI %u: %s cannot give 3.3 V, the slot signals at 1.8 V (eMMC only)", platform->Device->Id,
        SDHCI_PLATFORM_SUPPLY_VQMMC);
    platform->Signal = SDHCIPlatformSignal1V8;
    return OS_EOK;
}

static oserr_t
__SelectSignalVoltage(
    _In_  SDHCIController_t* controller,
    _Out_ enum SDBusSignal*  signalOut)
{
    SDHCIPlatform_t* platform = __Platform(controller);
    oserr_t          status;

    // Without "vqmmc" the board gives the lines no supply of their own, and
    // the slot signals at 3.3 V as before. Nothing is called, and the slot
    // cannot switch to 1.8 V. Linux lets the controller move the lines by
    // itself on such a host, but no board with this driver is known to need
    // that.
    if (!__HasSupply(platform, SD_FIRMWARE_SUPPLY_VQMMC)) {
        platform->Signal = SDHCIPlatformSignal3V3;
        *signalOut = SDBusSignal330;
        return OS_EOK;
    }

    // The choice is made once, at the first call during controller setup.
    // Every card power on selects the same voltage again, as the supply may
    // have been changed while the card was off. After an SD card switched
    // the lines to 1.8 V (__SwitchSignalTo180), this brings "vqmmc" back to
    // 3.3 V before the card gets power again.
    switch (platform->Signal) {
        case SDHCIPlatformSignalNotChosen:
            status = __ChooseSignal(platform);
            break;
        case SDHCIPlatformSignal3V3:
            status = __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_3V3_UV);
            break;
        case SDHCIPlatformSignal1V8:
            status = __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_1V8_UV);
            break;
        default:
            ERROR("SDHCI %u: unknown signaling state %u", platform->Device->Id, platform->Signal);
            return OS_EPROTOCOL;
    }
    if (status != OS_EOK) {
        return status;
    }
    *signalOut = platform->Signal == SDHCIPlatformSignal1V8 ? SDBusSignal180 : SDBusSignal330;
    return OS_EOK;
}

static oserr_t
__SwitchSignalTo180(
    _In_ SDHCIController_t* controller)
{
    SDHCIPlatform_t* platform = __Platform(controller);

    // The engine calls this only on a board with SDHCI_BOARD_SIGNAL_SWITCH,
    // which __DescribeBoard sets only for a slot that can switch. Any other
    // call is a fault in the module itself.
    if (!platform->CanSwitchTo1V8) {
        ERROR("SDHCI %u: asked to switch the lines to 1.8 V, but %s cannot switch",
            platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VQMMC);
        return OS_EPROTOCOL;
    }

    // DeviceSupplySetVoltage returns only after deviced has waited out the
    // regulator's settling time ("regulator-settling-time-us"), so the
    // supply is stable when this returns, as the hook must ensure. No
    // second wait is needed here. __SetSignalSupply logs a failure.
    return __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_1V8_UV);
}

static oserr_t
__PowerOn(
    _In_ SDHCIPlatform_t* platform)
{
    oserr_t status;

    // The engine has already set the signaling voltage through
    // __SelectSignalVoltage, so the card never sees its supply while the
    // I/O lines run at another level.
    if (__HasSupply(platform, SD_FIRMWARE_SUPPLY_VMMC)) {
        status = DeviceSupplySetState(platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VMMC, true);
        if (status != OS_EOK) {
            ERROR("SDHCI %u: switching %s on failed: %u", platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VMMC, status);
            return status;
        }
    }
    return OS_EOK;
}

static oserr_t
__PowerOff(
    _In_ SDHCIPlatform_t* platform)
{
    oserr_t status;

    // Without a card supply in the description there is nothing to switch,
    // and the setup line already said so.
    if (!__HasSupply(platform, SD_FIRMWARE_SUPPLY_VMMC)) {
        return OS_EOK;
    }

    status = DeviceSupplySetState(platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VMMC, false);
    if (status == OS_ENOTSUPPORTED) {
        // An always-on supply, as a soldered eMMC device can have. The card
        // keeps its power, so card setup starts from CMD0 without a power
        // cycle (see the eMMC section of the design). Only deviced's
        // regulator gives this code, from the firmware description. A failed
        // GPIO line under the regulator comes back as another error, such as
        // OS_EDEVFAULT, and fails the call below.
        if (!platform->PowerCycleLogged) {
            NOTICE("SDHCI %u: %s cannot be switched off, the card gets no power cycle",
                platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VMMC);
            platform->PowerCycleLogged = true;
        }
        return OS_EOK;
    }
    if (status != OS_EOK) {
        ERROR("SDHCI %u: switching %s off failed: %u", platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VMMC, status);
    }
    return status;
}

static oserr_t
__SetCardPower(
    _In_ SDHCIController_t* controller,
    _In_ enum SDBusPower    power)
{
    SDHCIPlatform_t* platform = __Platform(controller);

    if (power == SDBusPowerOn) {
        return __PowerOn(platform);
    }
    return __PowerOff(platform);
}

/////////////////////////////////////////////////////////////////////////////
// Setup, on the registration job.

static const char*
__CardDetectName(
    _In_ enum SDFirmwareCardDetect cardDetect)
{
    switch (cardDetect) {
        case SDFirmwareCardDetectHost:    return "host";
        case SDFirmwareCardDetectPolling: return "polling";
        case SDFirmwareCardDetectGpio:    return "gpio";
        default:                         return "unknown";
    }
}

static const char*
__WriteProtectName(
    _In_ enum SDFirmwareWriteProtect writeProtect)
{
    switch (writeProtect) {
        case SDFirmwareWriteProtectHost: return "host";
        case SDFirmwareWriteProtectNone: return "none";
        case SDFirmwareWriteProtectGpio: return "gpio";
        default:                        return "unknown";
    }
}

static void
__LogConfiguration(
    _In_ const SDHCIPlatform_t* platform)
{
    const SDFirmwareConfiguration_t* configuration = &platform->Configuration;
    char                             frequency[__FREQUENCY_TEXT_LENGTH];

    // One line, below the 255 characters a log entry holds
    // (OSKERNELLOG_MESSAGE_MAX). Polarity inputs are left out, as nothing uses
    // them yet. Of the timing hints only the answers for HS200 and for HS400
    // with enhanced strobe are shown (__BoardAllowsHs200 and
    // __BoardAllowsHs400Es), the hints the board values use. The config
    // range is left out too, and logged when a variant asks for it. "cd" is
    // the card detect policy and "wp" the write protect policy. "1v8 no"
    // means the board rules out 1.8 V on the lines ("no-1-8-v"), so the slot
    // never switches to 1.8 V. "1v8 yes" means the board allows it, and the
    // signaling voltage lines that follow say whether "vqmmc" can give it.
    if (configuration->MaxFrequency == 0) {
        snprintf(frequency, sizeof(frequency), "none");
    } else {
        snprintf(frequency, sizeof(frequency), "%u Hz", configuration->MaxFrequency);
    }

    NOTICE("SDHCI %u: SD config: memory slot, %u lines, max %s, %s, cd %s, wp %s, supplies%s%s%s, host reg %u, hs200 %s, hs400es %s, 1v8 %s",
        platform->Device->Id, configuration->BusWidth, frequency,
        configuration->Removable ? "removable" : "non-removable",
        __CardDetectName(configuration->CardDetect), __WriteProtectName(configuration->WriteProtect),
        __HasSupply(platform, SD_FIRMWARE_SUPPLY_VMMC) ? " vmmc" : "",
        __HasSupply(platform, SD_FIRMWARE_SUPPLY_VQMMC) ? " vqmmc" : "",
        configuration->Supplies == 0 ? " none" : "",
        platform->HostRegister,
        __BoardAllowsHs200(configuration) ? "yes" : "no",
        __BoardAllowsHs400Es(configuration) ? "yes" : "no",
        (configuration->Voltages & SD_FIRMWARE_SIGNAL_1V8) != 0 ? "yes" : "no"
    );
}

static oserr_t
__ManageSupply(
    _In_ SDHCIPlatform_t* platform,
    _In_ uint32_t         supply,
    _In_ const char*      name)
{
    oserr_t status;

    if (!__HasSupply(platform, supply)) {
        return OS_EOK;
    }
    status = DeviceSupplyManage(platform->Device->Id, name);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: taking over %s from DevicePrepare failed: %u", platform->Device->Id, name, status);
    }
    return status;
}

static oserr_t
__WiredWidth(
    _In_  const SDHCIPlatform_t* platform,
    _Out_ enum SDBusWidth*       widthOut)
{
    switch (platform->Configuration.BusWidth) {
        case 1: *widthOut = SDBusWidth1; return OS_EOK;
        case 4: *widthOut = SDBusWidth4; return OS_EOK;
        case 8: *widthOut = SDBusWidth8; return OS_EOK;
        default:
            // SDFirmwareDecode accepts only these widths, and setup replaces a
            // missing one with SDHCI_PLATFORM_DEFAULT_BUS_WIDTH, so this is a
            // fault in the module itself.
            ERROR("SDHCI %u: SD configuration reports %u data lines", platform->Device->Id,
                platform->Configuration.BusWidth);
            return OS_EPROTOCOL;
    }
}

static oserr_t
__DescribeBoard(
    _In_  SDHCIController_t*         controller,
    _In_  const SDHCICapabilities_t* capabilities,
    _Out_ SDHCIBoardValues_t*        valuesOut)
{
    SDHCIPlatform_t*                 platform = __Platform(controller);
    const SDFirmwareConfiguration_t* configuration = &platform->Configuration;
    oserr_t                          status;

    // The device tree describes the slot, so the capability register's slot
    // type is not used.
    (void)capabilities;
    status = __WiredWidth(platform, &valuesOut->WiredBusWidth);
    if (status != OS_EOK) {
        return status;
    }

    valuesOut->Removable = configuration->Removable != 0;
    valuesOut->MaximumClockHz = configuration->MaxFrequency;

    // The present state register reports the card only when the board leaves
    // detection to the host. "broken-cd" and "cd-gpios" mean the host's own
    // detect signal is not wired to the slot. The write protect bit of the
    // same register is only valid together with card detect.
    valuesOut->Flags = 0;
    if (configuration->CardDetect == SDFirmwareCardDetectHost) {
        valuesOut->Flags |= SDHCI_BOARD_CARD_DETECT;
        if (configuration->WriteProtect == SDFirmwareWriteProtectHost) {
            valuesOut->Flags |= SDHCI_BOARD_WRITE_PROTECT;
        }
    }

    // "broken-cd" is passed on, so a variant whose host refuses commands
    // without a detected card can force presence.
    if (configuration->CardDetect == SDFirmwareCardDetectPolling) {
        valuesOut->Flags |= SDHCI_BOARD_BROKEN_CARD_DETECT;
    }

    // Only the device tree says whether the board can carry HS200. A variant
    // may also read the flag, for example to select a clock source that
    // tuning needs.
    if (__BoardAllowsHs200(configuration)) {
        valuesOut->Flags |= SDHCI_BOARD_MMC_HS200;
    }

    // The same holds for HS400 with enhanced strobe. The BCM2712 variant
    // selects its delay line clock for this flag too.
    if (__BoardAllowsHs400Es(configuration)) {
        valuesOut->Flags |= SDHCI_BOARD_MMC_HS400_ES;
    }

    // Whether an SD card may switch the lines from 3.3 V to 1.8 V. The first
    // __SelectSignalVoltage call found it out, and the engine asks for the
    // board values after that call (capabilities.h).
    if (platform->CanSwitchTo1V8) {
        valuesOut->Flags |= SDHCI_BOARD_SIGNAL_SWITCH;
    }
    return OS_EOK;
}

const SDHCIBoard_t g_sdhciPlatformBoard = {
    .Name = "platform",
    .SelectRegisters = __SelectRegisters,
    .SelectConfigRegisters = __SelectConfigRegisters,
    .SelectInterruptSource = __SelectInterruptSource,
    .GetInputClock = __GetInputClock,
    .SelectSignalVoltage = __SelectSignalVoltage,
    .SwitchSignalTo180 = __SwitchSignalTo180,
    .SetCardPower = __SetCardPower,
    .DescribeBoard = __DescribeBoard
};

static oserr_t
__ReadRegisterPositions(
    _In_ SDHCIPlatform_t*            platform,
    _In_ const DeviceFirmwareNode_t* node)
{
    uint32_t regLength = 0;
    uint32_t namesLength;
    uint32_t stride;
    uint32_t ranges;
    uint32_t count;
    oserr_t  status;

    // Each "reg" entry is an address and a size in the parent's cell counts.
    // The counts are bounded first, so the stride cannot wrap around. A
    // missing "reg" keeps regLength at zero and is refused below.
    if (DeviceFirmwareNodeProperty(node, "reg", &regLength) == NULL) {
        regLength = 0;
    }

    stride = (node->ParentAddressCells <= 4 && node->ParentSizeCells <= 4) ?
        (node->ParentAddressCells + node->ParentSizeCells) * 4 : 0;
    if (stride == 0 || regLength == 0 || regLength % stride) {
        ERROR("SDHCI %u: reg length %u does not fit a stride of %u (cells %u and %u)",
              platform->Device->Id, regLength, stride, node->ParentAddressCells, node->ParentSizeCells);
        return OS_EINVALPARAMS;
    }

    ranges = regLength / stride;

    // Without names, the first range is the host registers.
    if (DeviceFirmwareNodeProperty(node, "reg-names", &namesLength) == NULL) {
        platform->HostRegister = 0;
        platform->ConfigRegister = SDHCI_PLATFORM_REGISTER_NONE;
        return OS_EOK;
    }

    status = DeviceFirmwareNodeStringIndex(node, "reg-names", "host", &platform->HostRegister, &count);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: reg-names is malformed or names no host range (%u)", platform->Device->Id, status);
        return OS_EINVALPARAMS;
    }

    // Every range needs exactly one name, or the positions are ambiguous.
    if (count != ranges) {
        ERROR("SDHCI %u: %u reg-names for %u ranges", platform->Device->Id, count, ranges);
        return OS_EINVALPARAMS;
    }

    status = DeviceFirmwareNodeStringIndex(node, "reg-names", "cfg", &platform->ConfigRegister, &count);
    if (status == OS_ENOENT) {
        platform->ConfigRegister = SDHCI_PLATFORM_REGISTER_NONE;
    } else if (status != OS_EOK) {
        ERROR("SDHCI %u: reg-names has a malformed cfg entry (%u)", platform->Device->Id, status);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static oserr_t
__ReadConfiguration(
    _In_ SDHCIPlatform_t* platform)
{
    DeviceFirmwareNode_t node;
    oserr_t              status;

    // deviced hands over the host's own firmware node. The SD layer decodes
    // the mmc-controller binding from it. The register ranges and their
    // names belong to the host controller's binding, so they are read here.
    // The node is not needed after that.
    status = DeviceFirmwareNodeRead(platform->Device->Id, &node);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: reading the firmware node failed: %u", platform->Device->Id, status);
        return status;
    }

    status = SDFirmwareDecode(&node, &platform->Configuration);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: decoding the SD configuration failed: %u", platform->Device->Id, status);
        DeviceFirmwareNodeDestroy(&node);
        return status;
    }

    status = __ReadRegisterPositions(platform, &node);
    DeviceFirmwareNodeDestroy(&node);
    if (status != OS_EOK) {
        return status;
    }

    // A node without "bus-width" leaves the number of lines to the host
    // controller, and the SDHCI register interface wires four.
    if (platform->Configuration.BusWidth == 0) {
        platform->Configuration.BusWidth = SDHCI_PLATFORM_DEFAULT_BUS_WIDTH;
    }
    return OS_EOK;
}

oserr_t
SDHCIPlatformSetup(
    _In_  SDHCIPlatform_t*       platform,
    _In_  Device_t*              device,
    _In_  SDHCIController_t*     controller,
    _Out_ const SDHCIVariant_t** variantOut,
    _Out_ const SDHCIBoard_t**   boardOut)
{
    const SDHCIVariant_t* variant;
    oserr_t               status;

    platform->Device = device;
    variant = SDHCIPlatformFindVariant(device);
    if (variant == NULL) {
        ERROR("SDHCI %u: no controller variant for platform device \"%s\"", device->Id,
            ((const PlatformDevice_t*)device)->Compatibles);
        return OS_ENOTSUPPORTED;
    }

    // The configuration is firmware data only. It decides whether this host
    // is touched at all, so it comes before any call that changes something.
    status = __ReadConfiguration(platform);
    if (status != OS_EOK) {
        return status;
    }
    
    if (platform->Configuration.Role != SDFirmwareRoleMemory) {
        NOTICE("SDHCI %u: host has an SDIO function (role %u) and is not a memory slot, left alone",
            device->Id, platform->Configuration.Role);
        return OS_ENOTSUPPORTED;
    }
    __LogConfiguration(platform);

    // Card setup runs the card's power cycle, so DevicePrepare must reserve
    // both supplies without switching them on.
    status = __ManageSupply(platform, SD_FIRMWARE_SUPPLY_VMMC, SDHCI_PLATFORM_SUPPLY_VMMC);
    if (status != OS_EOK) {
        return status;
    }
    status = __ManageSupply(platform, SD_FIRMWARE_SUPPLY_VQMMC, SDHCI_PLATFORM_SUPPLY_VQMMC);
    if (status != OS_EOK) {
        return status;
    }

    // The engine finds this state through the board hooks.
    controller->BoardContext = platform;
    *variantOut = variant;
    *boardOut = &g_sdhciPlatformBoard;
    return OS_EOK;
}
