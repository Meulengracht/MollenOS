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
 * Boot-time IOMMU hooks for x86 (dma/iommu.h). Intel and AMD units are not
 * supported yet, so x86 starts no unit and no PCI function has a route.
 */

#include <debug.h>
#include <dma/iommu.h>

void
ArchIommuDiscover(void)
{
    TRACE("ArchIommuDiscover: x86 starts no IOMMU unit");
}

void
ArchIommuStart(void)
{
    TRACE("ArchIommuStart: x86 starts no IOMMU unit");
}

oserr_t
ArchIommuWaitStarted(void)
{
    return OS_EOK;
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

    TRACE("ArchIommuResolvePci: %u:%04x has no IOMMU support on x86", segment, requesterId);
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchIommuGetPciWindows(
    _In_  uint32_t                 segment,
    _In_  uint8_t                  bus,
    _Out_ struct PciAddressWindow* windows,
    _In_  uint32_t                 capacity,
    _Out_ uint32_t*                countOut)
{
    _CRT_UNUSED(capacity);

    if (windows == NULL || countOut == NULL) {
        ERROR("ArchIommuGetPciWindows: missing output for %u:%02x", segment, bus);
        return OS_EINVALPARAMS;
    }

    TRACE("ArchIommuGetPciWindows: %u:%02x has no IOMMU support on x86", segment, bus);
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchIommuPollUnit(
    _In_  uint32_t              index,
    _Out_ struct DMAIOMMUUnit** unitOut,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut)
{
    if (unitOut == NULL || faults == NULL || capacity == 0 || countOut == NULL) {
        ERROR("ArchIommuPollUnit: invalid output or capacity %u for unit %u", capacity, index);
        return OS_EINVALPARAMS;
    }

    // x86 starts no unit, so no index has one.
    *countOut = 0;
    return OS_ENOENT;
}
