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
 * ARM64 GIC interrupt IDs in the interrupt table
 */

#include <arm64/layout.h>
#include <arch/aarch64/arch.h>
#include <debug.h>

#include <arm64/gic-ids.h>
#include "gic-table.h"

// Every GIC ID that may have a handler is also a valid table index.
_Static_assert(ARM64_GIC_SPECIAL_ID_BASE <= MAX_SUPPORTED_INTERRUPTS,
    "Classic GIC IDs must fit in the interrupt table");
_Static_assert(INTERRUPT_EXTENDED_SPI_MAX_COUNT == 0 ||
    INTERRUPT_EXTENDED_SPI_BASE + INTERRUPT_EXTENDED_SPI_MAX_COUNT <= MAX_SUPPORTED_INTERRUPTS,
    "Extended SPI IDs must fit in the interrupt table");
_Static_assert(INTERRUPT_LPI_SLOT_COUNT == 0 ||
    INTERRUPT_LPI_BASE + INTERRUPT_LPI_SLOT_COUNT <= MAX_SUPPORTED_INTERRUPTS,
    "LPI IDs must fit in the interrupt table");

// On RPi, table indexes from INTERRUPT_MESSAGE_BASE are the Pi 4 MSI
// controller's software numbers. No GIC ID may use them: the build has no
// extended SPIs and no LPI slots, so Arm64GicTableInitialize refuses an
// extended or LPI count, and classic IDs stop below the special IDs, which in
// turn end below the block.
#if defined(INTERRUPT_MESSAGE_BASE)
_Static_assert(INTERRUPT_EXTENDED_SPI_MAX_COUNT == 0,
    "RPi builds must not hand out extended SPIs over the MSI table indexes");
_Static_assert(INTERRUPT_LPI_SLOT_COUNT == 0,
    "RPi builds must not hand out LPIs");
_Static_assert(ARM64_GIC_SPECIAL_ID_LAST < INTERRUPT_MESSAGE_BASE,
    "Classic GIC IDs must end below the MSI table indexes");
#endif

// The GIC IDs that may have a handler, as set once at boot. All counts start
// at zero, so every check fails until Arm64GicTableInitialize has run.
static struct Arm64GicInterruptCounts g_layout;

oserr_t
Arm64GicTableInitialize(
    _In_ const struct Arm64GicInterruptCounts* counts)
{
    if (counts->InterruptCount > ARM64_GIC_SPECIAL_ID_BASE) {
        ERROR("Arm64GicTableInitialize: %u interrupt IDs reach the special IDs", counts->InterruptCount);
        return OS_EINVALPARAMS;
    }

    if (counts->ExtendedCount > INTERRUPT_EXTENDED_SPI_MAX_COUNT) {
        ERROR("Arm64GicTableInitialize: %u extended SPIs, this build supports at most %u",
            counts->ExtendedCount, INTERRUPT_EXTENDED_SPI_MAX_COUNT);
        return OS_EINVALPARAMS;
    }

    if (counts->LpiCount > INTERRUPT_LPI_SLOT_COUNT) {
        ERROR("Arm64GicTableInitialize: %u LPIs, this build supports at most %u",
            counts->LpiCount, INTERRUPT_LPI_SLOT_COUNT);
        return OS_EINVALPARAMS;
    }

    g_layout = *counts;
    return OS_EOK;
}

bool
Arm64GicHasTableSlot(
    _In_ unsigned int interruptId)
{
    // The GIC backend never reports a count above 1020, so the special IDs
    // 1020..1023 always fail here.
    if (interruptId < g_layout.InterruptCount) {
        return true;
    }
    if (interruptId >= INTERRUPT_EXTENDED_SPI_BASE &&
        interruptId - INTERRUPT_EXTENDED_SPI_BASE < g_layout.ExtendedCount) {
        return true;
    }
    return interruptId >= INTERRUPT_LPI_BASE &&
        interruptId - INTERRUPT_LPI_BASE < g_layout.LpiCount;
}
