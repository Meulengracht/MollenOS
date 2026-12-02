/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 */

//#define __TRACE
#include <firmware/tree/resources.h>
#include <firmware/bindings/interrupt.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/utils.h>

// The first GIC interrupt cell identifies whether the interrupt belongs to a
// shared peripheral or is private to a processor.
enum FdtGicInterruptType {
    // An interrupt from a shared peripheral, routed through the GIC.
    FdtGicInterruptTypeSpi = 0,
    // An interrupt private to a processor, with processor-specific routing.
    // This decoder does not handle PPIs because it only translates shared
    // peripheral interrupts.
    FdtGicInterruptTypePpi = 1,
    // A shared peripheral interrupt in the extended SPI range of GICv3.1.
    FdtGicInterruptTypeExtendedSpi = 2,
    // A processor-private interrupt in the extended PPI range. Not handled,
    // for the same reason as PPIs.
    FdtGicInterruptTypeExtendedPpi = 3
};

// GIC interrupt IDs where each shared type starts, and how many numbers the
// device tree allows for it. SPIs 0..987 are IDs 32..1019, IDs 1020..1023 are
// special. Extended SPIs 0..1023 are IDs 4096..5119.
#define FDT_GIC_SPI_BASE           32
#define FDT_GIC_SPI_COUNT          988U
#define FDT_GIC_EXTENDED_SPI_BASE  4096
#define FDT_GIC_EXTENDED_SPI_COUNT 1024U

static const char* g_SupportedCompatible[] = {
    "arm,gic-400",
    "arm,cortex-a15-gic",
    "arm,gic-v3"
};

static int
__IsSupportedCompatible(
    _In_  const struct FdtResources* resources)
{
    for (size_t i = 0; i < SIZEOF_ARRAY(g_SupportedCompatible); ++i) {
        if (FdtCompatible(&resources->View, g_SupportedCompatible[i])) {
            return 1;
        }
    }
    return 0;
}

// Require one supported trigger value. Combinations and additional bits
// cannot be represented by this decoder.
static int
__IsSupportedTriggerMode(
    _In_ int trigger)
{
    switch (trigger) {
        case FdtGicTriggerRisingEdge:
        case FdtGicTriggerFallingEdge:
        case FdtGicTriggerLevelHigh:
        case FdtGicTriggerLevelLow:
            return 1;
        default:
            return 0;
    }
}

int
FdtIsGicInterruptController(
    _In_ const struct FdtResources* resources)
{
    if (resources == NULL || !resources->IsInterruptController) {
        return 0;
    }
    return __IsSupportedCompatible(resources);
}

oserr_t
FdtGicInterrupt(
    _In_  const struct FdtResources* resources,
    _In_  const uint8_t*             cells,
    _Out_ struct FdtInterrupt*       interrupt)
{
    uint32_t type;
    uint32_t number;
    uint32_t trigger;
    int      line;

    TRACE("FdtGicInterrupt(resources=%u)", resources->Phandle);

    // Require a supported GIC node marked as an interrupt controller.
    if (!FdtIsGicInterruptController(resources)) {
        WARNING("FdtGicInterrupt: resource %u is not a supported GIC", resources->Phandle);
        return OS_ENOTSUPPORTED;
    }

    // Require the three-cell GIC format: interrupt type, number, and trigger.
    if (resources->InterruptCells != 3) {
        WARNING("FdtGicInterrupt: resource %u has unsupported cell count %u",
            resources->Phandle, resources->InterruptCells);
        return OS_ENOTSUPPORTED;
    }

    // Device Tree cells are 32-bit big-endian values.
    type = FdtReadBe32(cells);
    number = FdtReadBe32(cells + 4);
    trigger = FdtReadBe32(cells + 8);

    // Only shared peripheral interrupts are supported: classic SPIs and
    // extended SPIs. Each type counts its numbers from zero, so convert the
    // number to a GIC ID by adding where the type starts. IDs 0 through 31 are
    // reserved for software and processor interrupts. Whether this GIC has the
    // interrupt is checked by the kernel when the line is resolved.
    if (type == FdtGicInterruptTypeSpi && number < FDT_GIC_SPI_COUNT) {
        line = FDT_GIC_SPI_BASE + (int)number;
    } else if (type == FdtGicInterruptTypeExtendedSpi && number < FDT_GIC_EXTENDED_SPI_COUNT) {
        line = FDT_GIC_EXTENDED_SPI_BASE + (int)number;
    } else {
        WARNING("FdtGicInterrupt: resource %u invalid type %u number %u",
            resources->Phandle, type, number);
        return OS_ENOTSUPPORTED;
    }

    if (!__IsSupportedTriggerMode(trigger)) {
        WARNING("FdtGicInterrupt: resource %u invalid trigger %u", resources->Phandle, trigger);
        return OS_ENOTSUPPORTED;
    }

    // Preserve the controller phandle with the GIC ID.
    interrupt->Controller = resources->Phandle;
    interrupt->Line = line;

    // Use the common firmware flag format for a fixed, shareable hardware line.
    interrupt->Flags =
        INTERRUPT_ACPICONFORM_PRESENT |
        INTERRUPT_ACPICONFORM_FIXED |
        INTERRUPT_ACPICONFORM_SHAREABLE;

    // Set TRIGGERMODE for level signals. Edge signals leave this bit clear.
    if (trigger == FdtGicTriggerLevelHigh || trigger == FdtGicTriggerLevelLow) {
        interrupt->Flags |= INTERRUPT_ACPICONFORM_TRIGGERMODE;
    }

    // Set POLARITY for active-low signals: falling edges and low levels.
    if (trigger == FdtGicTriggerFallingEdge || trigger == FdtGicTriggerLevelLow) {
        interrupt->Flags |= INTERRUPT_ACPICONFORM_POLARITY;
    }

    TRACE("FdtGicInterrupt: controller %u line %i flags 0x%x",
        interrupt->Controller, interrupt->Line, interrupt->Flags);
    return OS_EOK;
}
