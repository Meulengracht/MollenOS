/**
 * Copyright, Philip Meulengracht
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
 * Fault inspection and sticky-flag latching for BCM2712 IOMMU units.
 */

#include <debug.h>

#include "private.h"

typedef struct __BCM2712FaultBit {
    uint32_t               Bit;
    enum DMAIOMMUFaultKind Kind;
    const char*            Name;
} __BCM2712FaultBit_t;

static const __BCM2712FaultBit_t g_faultBits[] = {
    { BCM2712_CTRL_PT_INVALID,      DMAIOMMUFaultNoMapping,    "PT_INVALID" },
    { BCM2712_CTRL_WRITE_VIOLATION, DMAIOMMUFaultPermission,   "WRITE_VIOLATION" },
    { BCM2712_CTRL_CAP_EXCEEDED,    DMAIOMMUFaultAddressRange, "CAP_EXCEEDED" }
};

_Static_assert(sizeof(g_faultBits) / sizeof(g_faultBits[0]) == BCM2712_FAULT_KIND_COUNT,
               "every sticky fault flag needs a log count");

// Adds one to the count of each fault kind in newFaults and logs a kind when
// its new count is a power of two (1, 2, 4, 8 and so on). That is the same
// rule DMAManagerReportFault uses for the faults of a domain. A count stops
// at UINT64_MAX.
//
// A fault kind is counted once each time its flag is newly saved, which is at
// most once per Poll, because only Poll clears PendingFaults. So the first
// fault of each kind is always logged with its VIO_ADDR, and a device that
// keeps faulting gives a line each time its count doubles. After translation
// turns on, the scaler keeps reading the firmware's framebuffer, which has no
// mapping, until the display module takes over (design section 5.4). Without
// this limit that gives a line every 100 ms.
// The count is in the line, so the number of faults that were only counted
// can still be worked out.
static void
__LogNewFaults(
    _In_ BCM2712IommuUnit_t* unit,
    _In_ uint32_t            newFaults,
    _In_ uint32_t            ctrl,
    _In_ uint32_t            vioAddr)
{
    for (uint32_t i = 0; i < BCM2712_FAULT_KIND_COUNT; i++) {
        uint64_t count;

        if ((newFaults & g_faultBits[i].Bit) == 0) {
            continue;
        }

        if (unit->FaultLogCounts[i] != UINT64_MAX) {
            unit->FaultLogCounts[i]++;
        }

        count = unit->FaultLogCounts[i];
        if ((count & (count - 1)) != 0) {
            continue;
        }

        WARNING("BCM2712CheckCtrl: unit 0x%llx latched %s fault %llu of this unit (CTRL=0x%x VIO_ADDR=0x%x)",
                (unsigned long long)unit->Description.RegisterBase, g_faultBits[i].Name,
                (unsigned long long)count, ctrl, vioAddr);
    }
}

oserr_t
BCM2712CheckCtrl(
    _In_      BCM2712IommuUnit_t* unit,
    _In_      bool                requireEnabled,
    _Out_Opt_ uint32_t*           ctrlOut)
{
    uint32_t ctrl;
    uint32_t sticky;
    uint32_t newFaults;
    uint32_t vioAddr;

    if (ctrlOut != NULL) {
        *ctrlOut = 0;
    }

    if (DMAIOMMUUnitBaseIsUnreliable(&unit->Base)) {
        return OS_ECANCELLED;
    }

    ctrl = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_CTRL);
    if (ctrlOut != NULL) {
        *ctrlOut = ctrl;
    }

    if (requireEnabled && (ctrl & BCM2712_CTRL_ENABLE) == 0) {
        ERROR("BCM2712CheckCtrl: unit 0x%llx disabled unexpectedly (CTRL=0x%x)",
              (unsigned long long)unit->Description.RegisterBase, ctrl);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EDEVFAULT);
        return OS_ECANCELLED;
    }

    sticky = ctrl & BCM2712_CTRL_STICKY_FAULTS;
    if (sticky != 0) {
        vioAddr = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_VIO_ADDR);
        newFaults = sticky & ~unit->PendingFaults;
        if (newFaults != 0) {
            __LogNewFaults(unit, newFaults, ctrl, vioAddr);
        }
        unit->PendingFaults |= sticky;
        unit->LastFaultCtrl = ctrl;
        unit->LastVioAddr = vioAddr;
    }
    return OS_EOK;
}

oserr_t
BCM2712FaultPoll(
    _In_  BCM2712IommuUnit_t* unit,
    _Out_ DMAIOMMUFault_t*    faults,
    _In_  uint32_t            capacity,
    _Out_ uint32_t*           countOut)
{
    uint32_t ctrlBefore;
    uint32_t hardwareSticky;
    uint32_t count = 0;
    oserr_t  status;

    if (unit == NULL || faults == NULL || capacity == 0 || countOut == NULL) {
        if (countOut != NULL) {
            *countOut = 0;
        }
        return OS_EINVALPARAMS;
    }

    *countOut = 0;

    // Nothing was written to the unit until ConnectHardwareIDs runs, so do not
    // expect ENABLE to be set while in Read state.
    if (unit->HardwareState == BCM2712IommuUnitRead) {
        return DMAIOMMUUnitCheck(unit->Base.Backend);
    }

    status = BCM2712CheckCtrl(unit, true, &ctrlBefore);
    if (status == OS_EOK) {
        hardwareSticky = ctrlBefore & BCM2712_CTRL_STICKY_FAULTS;
        if (hardwareSticky != 0) {
            __BCM2712Write32(
                unit->Base.Registers,
                BCM2712_REG_CTRL,
                BCM2712_CTRL_OPERATING | hardwareSticky
            );
            __BCM2712Barrier();
        }
    }

    for (uint32_t i = 0; i < SIZEOF_ARRAY(g_faultBits) && count < capacity; i++) {
        uint32_t bit = g_faultBits[i].Bit;

        if ((unit->PendingFaults & bit) == 0) {
            continue;
        }

        faults[count] = (DMAIOMMUFault_t) {
            .Kind = g_faultBits[i].Kind,
            .Flags = 0,
            .HardwareID = 0,
            .Code = unit->LastFaultCtrl,
            .DeviceAddress = 0
        };
        unit->PendingFaults &= ~bit;
        count++;
    }

    *countOut = count;
    return DMAIOMMUUnitCheck(unit->Base.Backend);
}
