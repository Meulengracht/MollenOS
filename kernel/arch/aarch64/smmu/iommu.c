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
 * Boot-time IOMMU hooks for AArch64 (dma/iommu.h). With VALI_ARM64_SMMU,
 * discovery decodes the IORT and probes the SMMU units that may be started,
 * and the iommu-start thread starts them (smmu/units.c). Progress is kept in
 * the shared start state of memory/dma/iommu-start.c. A PCI function behind a
 * started unit has a route. Without the option, discovery and start do
 * nothing and no PCI function has a route.
 */

#include <debug.h>
#include <dma/iommu.h>

#include "../../../memory/dma/iommu-start.h"
#if defined(VALI_ARM64_SMMU)
#include <threading.h>
#include "../../../acpi/pci.h"
#include "units.h"
#endif

void
ArchIommuDiscover(void)
{
#if defined(VALI_ARM64_SMMU)
    oserr_t status;

    // ArmSMMUUnitsDiscover logs each unit it skips. A failure here leaves every
    // unit as firmware set it up, and the boot continues.
    status = ArmSMMUUnitsDiscover();
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("ArchIommuDiscover: SMMU discovery failed, no unit will be started: %u", status);
    }
#else
    TRACE("ArchIommuDiscover: no SMMU unit is started in this build");
#endif
}

#if defined(VALI_ARM64_SMMU)
// Entry of the iommu-start thread. Finish is called after every unit record
// is written. A caller that sees the finished state in the start wait then
// also sees which units started.
static void
__StartUnits(
    _In_ void* argument)
{
    oserr_t status;

    _CRT_UNUSED(argument);

    ArmSMMUUnitsStart();
    status = DMAIOMMUStartFinish();
    if (status != OS_EOK) {
        ERROR("__StartUnits: recording that unit start finished failed: %u", status);
    }
}
#endif

void
ArchIommuStart(void)
{
#if defined(VALI_ARM64_SMMU)
    uuid_t  thread;
    oserr_t status;
    oserr_t finishStatus;

    if (!ArmSMMUUnitsPending()) {
        TRACE("ArchIommuStart: no SMMU unit waits to be started");
        return;
    }

    // The order matters. Begin fixes the shared deadline and marks start as
    // running before the thread exists, so the thread can never finish
    // before start has begun.
    status = DMAIOMMUStartBegin();
    if (status != OS_EOK) {
        ERROR("ArchIommuStart: unit start could not begin, no SMMU unit will be started: %u", status);
        return;
    }

    status = ThreadCreate(
        "iommu-start",
        __StartUnits,
        NULL,
        THREADING_KERNELMODE,
        UUID_INVALID,
        0,
        0,
        &thread
    );
    if (status != OS_EOK) {
        ERROR("ArchIommuStart: creating the iommu-start thread failed, no SMMU unit will be started: %u",
              status);

        // No thread will finish start, so finish it here. Otherwise every
        // caller of ArchIommuWaitStarted would wait for the whole deadline.
        finishStatus = DMAIOMMUStartFinish();
        if (finishStatus != OS_EOK) {
            ERROR("ArchIommuStart: recording that unit start finished failed: %u", finishStatus);
        }
    }
#else
    TRACE("ArchIommuStart: no SMMU unit is started in this build");
#endif
}

oserr_t
ArchIommuWaitStarted(void)
{
    return DMAIOMMUStartWait();
}

oserr_t
ArchIommuResolvePci(
    _In_  uint32_t         segment,
    _In_  uint16_t         requesterId,
    _Out_ DMAIOMMURoute_t* routeOut)
{
    if (routeOut == NULL) {
        ERROR("ArchIommuResolvePci: missing route output for %u:%04x", segment, requesterId);
        return OS_EINVALPARAMS;
    }

#if defined(VALI_ARM64_SMMU)
    return ArmSMMUUnitsResolvePci(segment, requesterId, routeOut);
#else
    TRACE("ArchIommuResolvePci: %u:%04x has no started SMMU unit in this build", segment, requesterId);
    return OS_ENOTSUPPORTED;
#endif
}

oserr_t
ArchIommuGetPciWindows(
    _In_  uint32_t                 segment,
    _In_  uint8_t                  bus,
    _Out_ struct PciAddressWindow* windows,
    _In_  uint32_t                 capacity,
    _Out_ uint32_t*                countOut)
{
    if (windows == NULL || countOut == NULL) {
        ERROR("ArchIommuGetPciWindows: missing output for %u:%02x", segment, bus);
        return OS_EINVALPARAMS;
    }

#if defined(VALI_ARM64_SMMU)
    // SMMU units in normal boots come from the ACPI IORT, so the PCI roots
    // behind them are ACPI roots.
    return AcpiPciGetMemoryWindows(segment, bus, windows, capacity, countOut);
#else
    _CRT_UNUSED(capacity);
    TRACE("ArchIommuGetPciWindows: %u:%02x has no started SMMU unit in this build", segment, bus);
    return OS_ENOTSUPPORTED;
#endif
}
