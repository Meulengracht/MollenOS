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
 * discovery decodes the IORT and probes the SMMU units that may be started
 * (smmu/units.c). No unit is started yet, so no PCI function has a route, and
 * the shared start state in memory/dma/iommu-start.c says that no unit start
 * was begun. Without the option, discovery does nothing.
 */

#include <debug.h>
#include <dma/iommu.h>

#include "../../../memory/dma/iommu-start.h"
#if defined(VALI_ARM64_SMMU)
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

    TRACE("ArchIommuResolvePci: %u:%04x has no started SMMU unit", segment, requesterId);
    return OS_ENOTSUPPORTED;
}
