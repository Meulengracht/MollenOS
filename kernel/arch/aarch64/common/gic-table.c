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
 * ARM64 GIC interrupt ID to interrupt table index mapping
 */

#include <arch/aarch64/arch.h>
#include <interrupts/types.h>
#include <debug.h>

#include "private.h"
#include "gic-table.h"

// The extended block must start after the classic IDs and the special IDs,
// and it must fit inside the shared interrupt table.
_Static_assert(INTERRUPT_EXTENDED_TABLE_BASE > ARM64_GIC_SPECIAL_ID_LAST,
    "Extended SPI table slots must not overlap classic GIC IDs");
_Static_assert(INTERRUPT_EXTENDED_TABLE_BASE + INTERRUPT_EXTENDED_SPI_MAX_COUNT <= MAX_SUPPORTED_INTERRUPTS,
    "Extended SPI table slots must fit in the interrupt table");

// On RPi, table slots from INTERRUPT_MESSAGE_BASE belong to the Pi 4 MSI
// controller. The extended SPI block must end before them.
#if defined(INTERRUPT_MESSAGE_BASE)
_Static_assert(INTERRUPT_EXTENDED_TABLE_BASE + INTERRUPT_EXTENDED_SPI_MAX_COUNT <= INTERRUPT_MESSAGE_BASE,
    "Extended SPI table slots must not overlap the MSI table slots");
#endif

// The GIC IDs that have a table slot, as set once at boot. Both counts start
// at zero, so every lookup fails until Arm64GicTableInitialize has run.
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
        ERROR("Arm64GicTableInitialize: %u extended SPIs, at most %u fit in the table",
            counts->ExtendedCount, INTERRUPT_EXTENDED_SPI_MAX_COUNT);
        return OS_EINVALPARAMS;
    }

    g_layout = *counts;
    return OS_EOK;
}

// The shared kernel builds interrupt group handles with INTERRUPT_GROUP_TAG in
// the low ten bits, and it refuses to reserve a table slot whose index ends in
// those bits. In the extended block that is slot 2047, used by ID 5119. Report
// that ID as unavailable here, so it is rejected before it reaches the table.
static int
__IsGroupTagIndex(
    _In_ uint32_t tableIndex)
{
    return (tableIndex & INTERRUPT_GROUP_TAG) == INTERRUPT_GROUP_TAG;
}

oserr_t
Arm64GicIdToTableIndex(
    _In_  unsigned int interruptId,
    _Out_ uint32_t*    tableIndex)
{
    uint32_t index;

    // Classic IDs use their own number as table index. The GIC backend never
    // reports a count above 1020, so special IDs 1020..1023 always fail here.
    if (interruptId < g_layout.InterruptCount) {
        *tableIndex = interruptId;
        return OS_EOK;
    }

    // Extended SPIs keep their order, but move down to the extended block.
    if (interruptId < INTERRUPT_EXTENDED_SPI_BASE ||
        interruptId - INTERRUPT_EXTENDED_SPI_BASE >= g_layout.ExtendedCount) {
        return OS_ENOENT;
    }

    index = INTERRUPT_EXTENDED_TABLE_BASE + (interruptId - INTERRUPT_EXTENDED_SPI_BASE);
    if (__IsGroupTagIndex(index)) {
        return OS_ENOENT;
    }
    
    *tableIndex = index;
    return OS_EOK;
}

oserr_t
Arm64GicTableIndexToId(
    _In_  uint32_t      tableIndex,
    _Out_ unsigned int* interruptId)
{
    if (tableIndex < g_layout.InterruptCount) {
        *interruptId = tableIndex;
        return OS_EOK;
    }

    if (tableIndex < INTERRUPT_EXTENDED_TABLE_BASE ||
        tableIndex - INTERRUPT_EXTENDED_TABLE_BASE >= g_layout.ExtendedCount ||
        __IsGroupTagIndex(tableIndex)) {
        return OS_ENOENT;
    }
    *interruptId = INTERRUPT_EXTENDED_SPI_BASE + (tableIndex - INTERRUPT_EXTENDED_TABLE_BASE);
    return OS_EOK;
}
