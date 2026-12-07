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
 * discovery decodes the IORT, probes the SMMU units that may be started and
 * adds them to the shared boot unit list (smmu/units.c). The shared list
 * starts them and polls them for faults (memory/dma/iommu/boot-units.c). A
 * PCI function behind a started unit has a route. The build sets
 * VALI_ARM64_SMMU for every generic build with ACPI support. Raspberry Pi
 * builds and builds of the native SMMUv3 boot test do not have it. In those
 * builds discovery adds no unit and no PCI function has a route.
 */

#include <debug.h>
#include <dma/iommu.h>

#if defined(VALI_ARM64_SMMU)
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
