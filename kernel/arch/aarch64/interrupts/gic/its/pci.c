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
 * The message controller of one PCI function on a generic AArch64 system, and
 * the doorbell page that the function writes to. Arm64ItsPciInitialize
 * registers both calls with the interrupt code (InterruptPciMessageOperations,
 * see interrupts/controller.h).
 *
 * A PCI function raises a message interrupt by writing to the doorbell of a
 * GICv3 ITS (Interrupt Translation Service). The bus adds a DeviceID to the
 * write, which the ACPI IORT table derives from the function's requester ID.
 * The ITS keeps one translation table per DeviceID, so each function gets a
 * message controller of its own (its-device.c), created the first time
 * deviced resolves the function's PciFunction identity.
 *
 * When a started SMMU translates the function's DMA, the doorbell write is
 * translated in the function's DMA domain too. The domain maps the doorbell
 * page when it is created, and asks for it through __GetDoorbellPage. Both
 * calls pick the unit with the same steps, so the page the domain maps is
 * always the one the function writes to.
 */

//#define __TRACE

#include <debug.h>
#include <dma/doorbell.h>
#include <dma/iommu.h>
#include <interrupts/controller.h>

#include <arch/iommu.h>
#include <arm64/gic-its.h>
#include <arm64/iort.h>
#include "its-unit.h"

// Step 1. Find the ITS group and the DeviceID of the function in the IORT.
// The IORT catalogue is built once at boot and never changes, so it can be
// read on any CPU. A system without an IORT, a function that no mapping
// covers and a firmware table the lookup cannot follow all mean that the
// function's messages reach no ITS the kernel knows, so all answer
// OS_ENOTSUPPORTED.
static oserr_t
__ResolveRoute(
    _In_  uint32_t           segment,
    _In_  uint16_t           requesterId,
    _Out_ ArmIortMsiRoute_t* routeOut)
{
    const ArmIortCatalogue_t* catalogue;
    oserr_t                   status;

    status = ArmIortGetCatalogue(&catalogue);
    if (status != OS_EOK) {
        TRACE("__ResolveRoute: %u:%04x has no ITS route, the IORT is not available: %u",
              segment, requesterId, status);
        return OS_ENOTSUPPORTED;
    }

    status = ArmIortResolvePciMsi(catalogue, segment, requesterId, routeOut);
    if (status == OS_ENOENT) {
        TRACE("__ResolveRoute: %u:%04x has no ITS route in the IORT", segment, requesterId);
        return OS_ENOTSUPPORTED;
    } else if (status != OS_EOK) {
        WARNING("__ResolveRoute: %u:%04x has no usable ITS route, the IORT lookup failed: %u",
                segment, requesterId, status);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Step 2. Take the first ITS of the group that is ready. A unit that failed
// at bring-up or later, a unit that is not used because LPIs are off, and a
// unit that the MADT does not list are skipped. Their bring-up has already
// logged why.
static oserr_t
__FindReadyUnit(
    _In_  uint32_t             segment,
    _In_  uint16_t             requesterId,
    _In_  const ArmIortNode_t* group,
    _Out_ Arm64ItsUnit_t**     unitOut)
{
    oserr_t status;

    for (uint32_t i = 0; i < group->ItsCount; i++) {
        status = Arm64ItsFindUnit(group->ItsIdentifiers[i], unitOut);
        if (status == OS_EOK) {
            return OS_EOK;
        }
        TRACE("__FindReadyUnit: %u:%04x skips GICv3 ITS %u: %u",
              segment, requesterId, group->ItsIdentifiers[i], status);
    }

    TRACE("__FindReadyUnit: %u:%04x has no ready GICv3 ITS in its group of %u",
          segment, requesterId, group->ItsCount);
    return OS_ENOTSUPPORTED;
}

// Steps 1 and 2: the ITS unit that the function's messages reach, and the
// route with the DeviceID they carry. Both calls of this file use it.
static oserr_t
__FindPciUnit(
    _In_  uint32_t           segment,
    _In_  uint16_t           requesterId,
    _Out_ ArmIortMsiRoute_t* routeOut,
    _Out_ Arm64ItsUnit_t**   unitOut)
{
    oserr_t status;

    status = __ResolveRoute(segment, requesterId, routeOut);
    if (status != OS_EOK) {
        return status;
    }

    return __FindReadyUnit(
        segment,
        requesterId,
        routeOut->ItsGroup,
        unitOut
    );
}

// Step 3. Decide which address the function writes its messages to. When no
// started SMMU unit translates its DMA, the write reaches the ITS at the
// physical address of the doorbell. An SMMU that is listed in the IORT but
// not started does not translate, and only changes the DeviceID, which step 1
// already did. When a started unit translates the DMA, the write goes through
// the function's DMA domain, and the function gets a controller only when
// that domain maps the doorbell page of the unit (DMATranslatedDomainMapDoorbells).
// A function without such a domain, for example one that was refused DMA,
// stays on INTx. SMMU units start in a kernel thread beside early userspace,
// and a unit that is still starting is reported as not started. So the start
// is waited for first, the way a DMA domain is created (ScDmaDomainCreate),
// and no unit can start after the answer.
static oserr_t
__FindDoorbellAddress(
    _In_  uint32_t                      segment,
    _In_  uint16_t                      requesterId,
    _In_  const Arm64ItsUnit_t*         unit,
    _Out_ enum Arm64ItsDoorbellAddress* addressOut)
{
    // The PCI path of the function is not known here, so PathLength is 0.
    const OSDmaRequester_t requester = {
        .Kind       = DMA_REQUESTER_PCI,
        .Segment    = segment,
        .Id         = requesterId,
        .PathLength = 0
    };
    DMAIOMMURoute_t route;
    uint64_t        page = Arm64ItsDoorbellPage(unit);
    uint64_t        deviceAddress;
    oserr_t         status;

    status = DMAIOMMUStartWait();
    if (status != OS_EOK) {
        ERROR("__FindDoorbellAddress: %u:%04x: waiting for the SMMU units to start failed: %u",
              segment, requesterId, status);
        return status;
    }

    // OS_ENOENT: no SMMU is on the path. OS_ENOTSUPPORTED: the SMMU on the
    // path was not started, or translates nothing for this function.
    status = ArchIommuResolvePci(&requester, &route);
    if (status == OS_ENOENT || status == OS_ENOTSUPPORTED) {
        *addressOut = Arm64ItsDoorbellPhysical;
        return OS_EOK;
    } else if (status != OS_EOK) {
        ERROR("__FindDoorbellAddress: %u:%04x: ArchIommuResolvePci failed: %u",
              segment, requesterId, status);
        return status;
    }

    status = DMADoorbellGetPciDeviceAddress(
        segment,
        requesterId,
        page,
        &deviceAddress
    );
    if (status != OS_EOK) {
        WARNING("__FindDoorbellAddress: %u:%04x gets no MSI, its DMA goes through a started SMMU and its "
                "DMA domain does not map doorbell page %llx of GICv3 ITS %u: %u",
                segment, requesterId, page, unit->Description->Identifier, status);
        return OS_ENOTSUPPORTED;
    }

    TRACE("__FindDoorbellAddress: %u:%04x writes doorbell page %llx at device address %llx",
          segment, requesterId, page, deviceAddress);
    *addressOut = Arm64ItsDoorbellTranslated;
    return OS_EOK;
}

// CreateController of InterruptPciMessageOperations.
static oserr_t
__CreateController(
    _In_  uint32_t segment,
    _In_  uint16_t requesterId,
    _Out_ uuid_t*  idOut)
{
    const InterruptMessageControllerIdentity_t identity = {
        .Version      = 1,
        .Kind         = InterruptMessageControllerKindPciFunction,
        .FirmwareNode = segment,
        .RequesterId  = requesterId
    };
    enum Arm64ItsDoorbellAddress address;
    ArmIortMsiRoute_t            route;
    Arm64ItsUnit_t*              unit;
    oserr_t                      status;

    status = __FindPciUnit(segment, requesterId, &route, &unit);
    if (status != OS_EOK) {
        return status;
    }

    status = __FindDoorbellAddress(segment, requesterId, unit, &address);
    if (status != OS_EOK) {
        return status;
    }

    // Step 4. The record checks the DeviceID against the device table and
    // refuses a DeviceID that already has a record on the unit, which is
    // how a second caller for the same function gets OS_EEXISTS.
    status = Arm64ItsCreateDeviceController(unit, route.DeviceId, &identity, address, idOut);
    if (status != OS_EOK) {
        ERROR("__CreateController: %u:%04x: GICv3 ITS %u DeviceID %u: creating the "
              "controller failed: %u",
              segment, requesterId, unit->Description->Identifier, route.DeviceId, status);
        return status;
    }

    DEBUG("GICv3 ITS PCI function: segment=%u requester=%04x its=%u device-id=%u controller=%u doorbell=%s",
          segment, requesterId, unit->Description->Identifier, route.DeviceId, *idOut,
          address == Arm64ItsDoorbellTranslated ? "translated" : "physical");
    return OS_EOK;
}

// GetDoorbellPage of InterruptPciMessageOperations.
static oserr_t
__GetDoorbellPage(
    _In_  uint32_t  segment,
    _In_  uint16_t  requesterId,
    _Out_ uint64_t* doorbellPageOut)
{
    ArmIortMsiRoute_t route;
    Arm64ItsUnit_t*   unit;
    oserr_t           status;

    // The same steps as __CreateController, so the domain maps the doorbell
    // of the unit the controller is created on.
    status = __FindPciUnit(segment, requesterId, &route, &unit);
    if (status != OS_EOK) {
        return status;
    }

    *doorbellPageOut = Arm64ItsDoorbellPage(unit);
    TRACE("__GetDoorbellPage: %u:%04x writes to GICv3 ITS %u, doorbell page %llx",
          segment, requesterId, unit->Description->Identifier, *doorbellPageOut);
    return OS_EOK;
}

oserr_t
Arm64ItsPciInitialize(void)
{
    const struct InterruptPciMessageOperations operations = {
        .CreateController = __CreateController,
        .GetDoorbellPage  = __GetDoorbellPage
    };

    // A refusal is logged there with its reason, and by the caller.
    return InterruptPciMessageRegisterOperations(&operations);
}
