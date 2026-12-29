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
 * Interrupt doorbells in translated DMA domains (dma/doorbell.h). The
 * domain code keeps the doorbell mappings of each domain. This file finds the
 * domain of a PCI function for the interrupt code.
 */

//#define __TRACE

#include <debug.h>
#include <arch/iommu.h>
#include <dma/attachment.h>
#include <dma/doorbell.h>
#include <dma/iommu.h>

#include "domain_internal.h"

// Hold manager->Lock, and pass a Ready domain whose connection is Connected.
// Its doorbell list does not change then (see struct DMATranslatedDomain).
static oserr_t
__FindDoorbellLocked(
    _In_  const DMATranslatedDomain_t* domain,
    _In_  uint64_t                     physicalPage,
    _Out_ uint64_t*                    deviceAddressOut)
{
    for (uint32_t i = 0; i < domain->DoorbellCount; i++) {
        if (domain->Doorbells[i].PhysicalPage == physicalPage) {
            *deviceAddressOut = domain->Doorbells[i].DeviceAddress;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

oserr_t
DMAManagerFindDoorbell(
    _In_  DMAManager_t*   manager,
    _In_  DMAIOMMUUnit_t* unit,
    _In_  uint32_t        hardwareID,
    _In_  uint64_t        physicalPage,
    _Out_ uint64_t*       deviceAddressOut)
{
    DMATranslatedDomain_t* domain;
    oserr_t                status;

    if (manager == NULL || unit == NULL || deviceAddressOut == NULL) {
        ERROR("DMAManagerFindDoorbell: invalid manager %p, unit %p or output %p",
              (void*)manager, (void*)unit, (void*)deviceAddressOut);
        return OS_EINVALPARAMS;
    }

    // A domain that is not connected yet, or no longer, translates nothing
    // for its devices, so its doorbell is of no use to them.
    MutexLock(&manager->Lock);
    if (manager->State != DMAManagerLive) {
        status = OS_ECANCELLED;
    } else {
        domain = DMADomainFindReadyLocked(manager, unit, hardwareID);
        if (domain == NULL || domain->ConnectionState != DMAConnectionConnected) {
            status = OS_ENOENT;
        } else {
            status = __FindDoorbellLocked(domain, physicalPage, deviceAddressOut);
        }
    }
    MutexUnlock(&manager->Lock);

    TRACE("DMAManagerFindDoorbell: unit %p hardware ID %u doorbell page 0x%llx: %u",
          (void*)unit, hardwareID, (unsigned long long)physicalPage, status);
    return status;
}

oserr_t
DMADoorbellGetPciDeviceAddress(
    _In_  uint32_t  segment,
    _In_  uint16_t  requesterId,
    _In_  uint64_t  physicalPage,
    _Out_ uint64_t* deviceAddressOut)
{
    // The interrupt code knows no PCI path, so PathLength is 0.
    const OSDmaRequester_t requester = {
        .Kind       = DMA_REQUESTER_PCI,
        .Segment    = segment,
        .Id         = requesterId,
        .PathLength = 0
    };
    DMAManager_t*   manager;
    DMAIOMMURoute_t route;
    oserr_t         status;

    if (deviceAddressOut == NULL) {
        ERROR("DMADoorbellGetPciDeviceAddress: %u:%04x: no output", segment, requesterId);
        return OS_EINVALPARAMS;
    }

    // The function's IOMMU unit and hardware ID name its domain, as they do
    // for a fault report. A domain holds a hardware ID alone on its unit, so
    // the search finds at most one. The route never changes after the start
    // wait, so a lookup here gives the answer the domain was created with.
    status = ArchIommuResolvePci(&requester, &route);
    if (status != OS_EOK) {
        TRACE("DMADoorbellGetPciDeviceAddress: %u:%04x has no translated DMA: %u",
              segment, requesterId, status);
        return OS_ENOENT;
    }

    manager = DMAManagerReferenceCurrent();
    if (manager == NULL) {
        TRACE("DMADoorbellGetPciDeviceAddress: %u:%04x: no DMA manager, so no domain", segment, requesterId);
        return OS_ENOENT;
    }

    status = DMAManagerFindDoorbell(manager, route.Unit, route.HardwareID, physicalPage, deviceAddressOut);
    if (status != OS_EOK) {
        TRACE("DMADoorbellGetPciDeviceAddress: %u:%04x hardware ID 0x%x: no mapping of doorbell page 0x%llx: %u",
              segment, requesterId, route.HardwareID, (unsigned long long)physicalPage, status);
    }
    DMAManagerRelease(&manager);
    return status;
}
