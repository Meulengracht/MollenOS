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
#include <ddk/utils.h>
#include <string.h>

#include "access.h"
#include "capabilities.h"
#include "controller.h"
#include "registers.h"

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

static oserr_t
__ApplyBoardValues(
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
    // then add what only the bus and the board know: the input clock and the
    // board values.
    status = __ApplyInputClock(controller);
    if (status != OS_EOK) {
        return status;
    }
    return __ApplyBoardValues(controller);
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

    // The fastest clock is the base clock itself. Without high-speed support
    // the host is only specified up to the default speed of 25 MHz.
    maximum = capabilities->BaseClockHz;
    if ((capabilities->HostFlags & SD_HOST_FLAG_HIGH_SPEED) == 0 && maximum > SDHCI_DEFAULT_SPEED_CLOCK_HZ) {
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

oserr_t
SDHCICapabilitiesDeriveLimits(
    _In_ SDHCIController_t* controller)
{
    const SDHCICapabilities_t* capabilities = &controller->Capabilities;
    SDHostLimits_t*            limits = &controller->Host.Limits;
    oserr_t                    status;

    status = __DeriveClockLimits(controller);
    if (status != OS_EOK) {
        return status;
    }

    limits->BusWidths = capabilities->BusWidths | SD_HOST_BUS_WIDTH_1;
    limits->SignalVoltages = SD_HOST_SIGNAL_330;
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
