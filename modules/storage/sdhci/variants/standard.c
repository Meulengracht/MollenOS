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
 * Standard SDHCI controller variant. PCI hosts use it. The register access
 * functions are exported for variants whose host takes standard accesses,
 * such as the BCM2712 variant.
 *
 * Logging: each failure is logged once here, with the device ID. The engine
 * propagates the error without logging it again.
 */

#define __TRACE
#include <ddk/utils.h>

#include "../controller.h"
#include "../registers.h"
#include "standard.h"

#define __HZ_PER_MHZ    1000000U

// Base clock bits that exist from version 3 only. A version 2 host must keep
// them zero.
#define __CAPS_BASE_CLOCK_V3_ONLY (SDHCI_CAPS_BASE_CLOCK_MASK_V3 & ~SDHCI_CAPS_BASE_CLOCK_MASK_V2)

// Maximum block length field value that the specification reserves.
#define __CAPS_MAX_BLOCK_RESERVED 3U

// What the host version and capability registers read as when no device
// answers at the address, for example a PCI host that does not decode its
// BAR: every bit set.
#define __ABSENT_VERSION      0xFFFFU
#define __ABSENT_CAPABILITIES 0xFFFFFFFFU

uint8_t
SDHCIStandardRead8(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    return (uint8_t)DeviceIoRead(&controller->Registers, offset, sizeof(uint8_t));
}

uint16_t
SDHCIStandardRead16(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    return (uint16_t)DeviceIoRead(&controller->Registers, offset, sizeof(uint16_t));
}

uint32_t
SDHCIStandardRead32(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    return (uint32_t)DeviceIoRead(&controller->Registers, offset, sizeof(uint32_t));
}

oserr_t
SDHCIStandardWrite8(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint8_t            value)
{
    return DeviceIoWrite(&controller->Registers, offset, value, sizeof(uint8_t));
}

oserr_t
SDHCIStandardWrite16(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint16_t           value)
{
    return DeviceIoWrite(&controller->Registers, offset, value, sizeof(uint16_t));
}

oserr_t
SDHCIStandardWrite32(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint32_t           value)
{
    return DeviceIoWrite(&controller->Registers, offset, value, sizeof(uint32_t));
}

uint32_t
SDHCIStandardWriteDelayUs(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           cardClockHz)
{
    // A standard host accepts back-to-back register writes at every clock.
    (void)controller;
    (void)cardClockHz;
    return 0;
}

static oserr_t
__DecodeBaseClock(
    _In_  SDHCIController_t*            controller,
    _In_  const SDHCIRawCapabilities_t* raw,
    _In_  uint8_t                       specVersion,
    _Out_ uint32_t*                     baseClockHzOut)
{
    uint32_t field;

    if (specVersion >= SDHCI_SPEC_300) {
        field = (raw->Capabilities & SDHCI_CAPS_BASE_CLOCK_MASK_V3) >> SDHCI_CAPS_BASE_CLOCK_SHIFT;
    } else {
        // Before version 3 the field has 6 bits. Set bits above it mean the
        // host uses a layout its version does not describe.
        if ((raw->Capabilities & __CAPS_BASE_CLOCK_V3_ONLY) != 0) {
            ERROR("SDHCI %u: version 2 host sets reserved base clock bits (capabilities 0x%08x)",
                controller->Device->Id, raw->Capabilities);
            return OS_ENOTSUPPORTED;
        }
        field = (raw->Capabilities & SDHCI_CAPS_BASE_CLOCK_MASK_V2) >> SDHCI_CAPS_BASE_CLOCK_SHIFT;
    }
    *baseClockHzOut = field * __HZ_PER_MHZ;
    return OS_EOK;
}

static oserr_t
__DecodeSlotType(
    _In_    SDHCIController_t*            controller,
    _In_    const SDHCIRawCapabilities_t* raw,
    _In_    uint8_t                       specVersion,
    _InOut_ SDHCICapabilities_t*          capabilities)
{
    uint32_t slotType;

    // Version 2 has no slot type field. Its slots are removable.
    if (specVersion < SDHCI_SPEC_300) {
        capabilities->HostFlags |= SD_HOST_FLAG_REMOVABLE;
        return OS_EOK;
    }

    slotType = (raw->Capabilities & SDHCI_CAPS_SLOT_TYPE_MASK) >> SDHCI_CAPS_SLOT_TYPE_SHIFT;
    if (slotType == SDHCI_CAPS_SLOT_REMOVABLE) {
        capabilities->HostFlags |= SD_HOST_FLAG_REMOVABLE;
        return OS_EOK;
    }
    if (slotType == SDHCI_CAPS_SLOT_EMBEDDED) {
        return OS_EOK;
    }
    ERROR("SDHCI %u: slot type %u (shared bus or reserved) is not supported",
        controller->Device->Id, slotType);
    return OS_ENOTSUPPORTED;
}

static void
__DecodeUhsModes(
    _In_    const SDHCIRawCapabilities_t* raw,
    _In_    uint8_t                       specVersion,
    _InOut_ SDHCICapabilities_t*          capabilities)
{
    // The SD UHS-I bus speed modes and the SDR50 tuning bit are in the high
    // capabilities word, which exists from version 3. The engine decides
    // later whether the slot can use them (SDHCICapabilitiesDeriveLimits).
    if (specVersion < SDHCI_SPEC_300) {
        return;
    }
    if ((raw->Capabilities1 & SDHCI_CAPS1_SDR50) != 0) {
        capabilities->Timings |= SD_HOST_TIMING_SD_SDR50;
    }
    if ((raw->Capabilities1 & SDHCI_CAPS1_SDR104) != 0) {
        capabilities->Timings |= SD_HOST_TIMING_SD_SDR104;
    }
    if ((raw->Capabilities1 & SDHCI_CAPS1_DDR50) != 0) {
        capabilities->Timings |= SD_HOST_TIMING_SD_DDR50;
    }
    capabilities->Sdr50NeedsTuning = (raw->Capabilities1 & SDHCI_CAPS1_SDR50_TUNING) != 0;
}

static void
__DecodeRetuning(
    _In_    const SDHCIRawCapabilities_t* raw,
    _In_    uint8_t                       specVersion,
    _InOut_ SDHCICapabilities_t*          capabilities)
{
    uint32_t mode;

    // The re-tuning mode is in the high capabilities word, which exists from
    // version 3. Linux enables the re-tuning event for modes 2 and 3 only
    // (sdhci_set_default_irqs), and so does the engine.
    if (specVersion < SDHCI_SPEC_300) {
        return;
    }
    mode = (raw->Capabilities1 & SDHCI_CAPS1_RETUNING_MODE_MASK) >> SDHCI_CAPS1_RETUNING_MODE_SHIFT;
    capabilities->RetuneInterrupt = mode == SDHCI_CAPS1_RETUNING_MODE_2 || mode == SDHCI_CAPS1_RETUNING_MODE_3;
}

static oserr_t
__CheckVersion(
    _In_ SDHCIController_t*            controller,
    _In_ const SDHCIRawCapabilities_t* raw,
    _In_ uint8_t                       specVersion)
{
    if (raw->Version == __ABSENT_VERSION || raw->Capabilities == __ABSENT_CAPABILITIES) {
        ERROR("SDHCI %u: host does not answer (version 0x%04x, capabilities 0x%08x)",
            controller->Device->Id, raw->Version, raw->Capabilities);
        return OS_ENOTSUPPORTED;
    }
    if (specVersion == SDHCI_SPEC_100) {
        ERROR("SDHCI %u: version 1.00 host has no ADMA2", controller->Device->Id);
        return OS_ENOTSUPPORTED;
    }
    if (specVersion > SDHCI_SPEC_420) {
        ERROR("SDHCI %u: unknown specification version 0x%02x", controller->Device->Id, specVersion);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
SDHCIStandardDecodeCapabilities(
    _In_  SDHCIController_t*            controller,
    _In_  const SDHCIRawCapabilities_t* raw,
    _Out_ SDHCICapabilities_t*          capabilitiesOut)
{
    uint8_t  specVersion = (uint8_t)(raw->Version & SDHCI_HOST_VERSION_SPEC_MASK);
    uint32_t maximumBlockField;
    oserr_t  status;

    status = __CheckVersion(controller, raw, specVersion);
    if (status != OS_EOK) {
        return status;
    }

    capabilitiesOut->SpecVersion = specVersion;
    status = __DecodeBaseClock(controller, raw, specVersion, &capabilitiesOut->BaseClockHz);
    if (status != OS_EOK) {
        return status;
    }

    maximumBlockField = (raw->Capabilities & SDHCI_CAPS_MAX_BLOCK_MASK) >> SDHCI_CAPS_MAX_BLOCK_SHIFT;
    if (maximumBlockField == __CAPS_MAX_BLOCK_RESERVED) {
        ERROR("SDHCI %u: maximum block length field holds the reserved value 3",
            controller->Device->Id);
        return OS_ENOTSUPPORTED;
    }
    capabilitiesOut->MaximumBlockSize = 512U << maximumBlockField;

    status = __DecodeSlotType(controller, raw, specVersion, capabilitiesOut);
    if (status != OS_EOK) {
        return status;
    }

    // Every SDHCI host drives four data lines. Eight lines are an option of
    // version 3 and later.
    capabilitiesOut->BusWidths = SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4;
    if (specVersion >= SDHCI_SPEC_300 && (raw->Capabilities & SDHCI_CAPS_8BIT) != 0) {
        capabilitiesOut->BusWidths |= SD_HOST_BUS_WIDTH_8;
    }
    capabilitiesOut->Timings = SD_HOST_TIMING_DEFAULT;
    if ((raw->Capabilities & SDHCI_CAPS_HIGH_SPEED) != 0) {
        capabilitiesOut->Timings |= SD_HOST_TIMING_HIGH_SPEED;
    }

    // MMC HS200 runs in the SDR104 mode of the high capabilities word, which
    // exists from version 3. Linux's sdhci_setup_host takes HS200 from the
    // same bit.
    if (specVersion >= SDHCI_SPEC_300 && (raw->Capabilities1 & SDHCI_CAPS1_SDR104) != 0) {
        capabilitiesOut->Timings |= SD_HOST_TIMING_MMC_HS200;
    }
    __DecodeUhsModes(raw, specVersion, capabilitiesOut);
    __DecodeRetuning(raw, specVersion, capabilitiesOut);

    capabilitiesOut->Voltages = raw->Capabilities &
        (SDHCI_CAPS_VOLTAGE_330 | SDHCI_CAPS_VOLTAGE_300 | SDHCI_CAPS_VOLTAGE_180);

    capabilitiesOut->DmaEngine = SDHCI_DMA_ENGINE_UNKNOWN;
    if ((raw->Capabilities & SDHCI_CAPS_ADMA2) != 0) {
        capabilitiesOut->DmaEngine = SDHCI_DMA_ENGINE_ADMA2;
        if (specVersion >= SDHCI_SPEC_300 && (raw->Capabilities & SDHCI_CAPS_64BIT_V3) != 0) {
            capabilitiesOut->DmaEngine = SDHCI_DMA_ENGINE_ADMA2_64;
        }
    }
    capabilitiesOut->MaximumClockHz = UINT32_MAX;
    capabilitiesOut->MinimumClockHz = 0;
    capabilitiesOut->DmaAddressLimit = UINT64_MAX;
    return OS_EOK;
}

static oserr_t
__InterpretCapabilities(
    _In_  SDHCIController_t*            controller,
    _In_  const SDHCIRawCapabilities_t* raw,
    _Out_ SDHCICapabilities_t*          capabilitiesOut)
{
    // A standard host reports its capabilities correctly, so there is
    // nothing to correct after decoding them.
    return SDHCIStandardDecodeCapabilities(controller, raw, capabilitiesOut);
}

oserr_t
SDHCIStandardRestoreConfiguration(
    _In_ SDHCIController_t* controller)
{
    // The standard variant changes no registers of its own.
    (void)controller;
    return OS_EOK;
}

oserr_t
SDHCIStandardConfigureBus(
    _In_ SDHCIController_t*     controller,
    _In_ const SDBusSettings_t* settings)
{
    // A standard host needs nothing beyond the standard registers the engine
    // writes for the bus settings.
    (void)controller;
    (void)settings;
    return OS_EOK;
}

const SDHCIVariant_t g_sdhciStandardVariant = {
    .Name = "standard",
    .Flags = SDHCI_VARIANT_ADMA2_64,
    .ContextSize = 0,
    .RegisterWindowSize = SDHCI_REGISTER_WINDOW_SIZE,
    .ConfigWindowSize = 0,
    .Read8 = SDHCIStandardRead8,
    .Read16 = SDHCIStandardRead16,
    .Read32 = SDHCIStandardRead32,
    .Write8 = SDHCIStandardWrite8,
    .Write16 = SDHCIStandardWrite16,
    .Write32 = SDHCIStandardWrite32,
    .WriteDelayUs = SDHCIStandardWriteDelayUs,
    .InterpretCapabilities = __InterpretCapabilities,
    .RestoreConfiguration = SDHCIStandardRestoreConfiguration,
    .ConfigureBus = SDHCIStandardConfigureBus
};
