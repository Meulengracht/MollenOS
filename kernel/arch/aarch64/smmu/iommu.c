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
 * Boot-time IOMMU hooks for AArch64 (dma/iommu.h). No SMMU unit is started
 * from here yet, so discovery finds nothing to start and no PCI function has
 * a route. The wait uses the shared start state in memory/dma/iommu-start.c,
 * which says that no unit start was begun.
 */

#include <debug.h>
#include <dma/iommu.h>

#include "../../../memory/dma/iommu-start.h"

void
ArchIommuDiscover(void)
{
    TRACE("ArchIommuDiscover: no SMMU unit is started in this build");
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
