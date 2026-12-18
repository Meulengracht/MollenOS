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
} __BCM2712FaultBit_t;

static const __BCM2712FaultBit_t g_faultBits[] = {
    { BCM2712_CTRL_PT_INVALID,      DMAIOMMUFaultNoMapping },
    { BCM2712_CTRL_WRITE_VIOLATION, DMAIOMMUFaultPermission },
    { BCM2712_CTRL_CAP_EXCEEDED,    DMAIOMMUFaultAddressRange }
};

oserr_t
BCM2712CheckCtrl(
    _In_      BCM2712IommuUnit_t* unit,
    _In_      bool                requireEnabled,
    _Out_Opt_ uint32_t*           ctrlOut)
{
    uint32_t ctrl;
    uint32_t sticky;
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
        if ((sticky & ~unit->PendingFaults) != 0) {
            WARNING("BCM2712CheckCtrl: unit 0x%llx latched fault CTRL=0x%x VIO_ADDR=0x%x",
                    (unsigned long long)unit->Description.RegisterBase, ctrl, vioAddr);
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
