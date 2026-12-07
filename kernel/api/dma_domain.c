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
 * System calls for translated DMA domains (docs/iommu-patch-4b.md, B4). The
 * device manager creates a domain, registers its devices into it and
 * destroys it. The kernel finds the IOMMU unit and the hardware ID of every
 * requester, and picks the address settings of the domain (B5).
 */

//#define __TRACE

#include <debug.h>
#include <dma/attachment.h>
#include <dma/iommu.h>
#include <heap.h>
#include <memoryspace.h>
#include <string.h>

#include "../memory/dma/domain.h"
#include "../memory/dma/domain_layout.h"
#include "../memory/dma/iommu-start.h"

// Most memory windows a domain collects from the PCI roots of its requesters.
// Requesters below one root share its windows, which are collected once.
#define __DOMAIN_MAX_WINDOWS (2U * DMA_DOMAIN_MAX_RESERVED)

// Working memory of one DmaDomainCreate call. It is too large for the kernel
// stack, so it is allocated for the call.
// Parameters:  the copy of the caller's request.
// HardwareIDs: the hardware ID of each requester, in request order.
// Windows:     memory windows of the PCI roots, without duplicates.
// Layout:      the address settings that the domain is created with.
typedef struct __DomainCreateWork {
    OSDmaDomainParameters_t Parameters;
    uint32_t                HardwareIDs[DMA_DOMAIN_MAX_MEMBERS];
    struct PciAddressWindow Windows[__DOMAIN_MAX_WINDOWS];
    uint32_t                WindowCount;
    DMADomainLayout_t       Layout;
} __DomainCreateWork_t;

// Checks the parts of a create request that the domain code does not check
// itself. Duplicate or invalid devices and an invalid host are refused when
// the domain is created. Unused entries must be zero, so a later version can
// give them a meaning.
static oserr_t
__ValidateCreateParameters(
    _In_ const OSDmaDomainParameters_t* parameters)
{
    if (parameters->Version != DMA_ATTACHMENT_VERSION || parameters->Flags != 0 ||
        parameters->Reserved != 0 ||
        parameters->RequesterCount == 0 || parameters->RequesterCount > DMA_DOMAIN_MAX_MEMBERS ||
        parameters->DeviceCount == 0 || parameters->DeviceCount > DMA_DOMAIN_MAX_MEMBERS) {
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < DMA_DOMAIN_MAX_MEMBERS; i++) {
        const OSDmaRequester_t* requester = &parameters->Requesters[i];

        if (i >= parameters->RequesterCount) {
            if (requester->Kind != 0 || requester->Segment != 0 ||
                requester->Id != 0 || requester->Reserved != 0) {
                return OS_EINVALPARAMS;
            }
            continue;
        }

        if (requester->Kind != DMA_REQUESTER_PCI || requester->Reserved != 0 || requester->Id > UINT16_MAX) {
            return OS_EINVALPARAMS;
        }

        for (uint32_t j = 0; j < i; j++) {
            if (parameters->Requesters[j].Segment == requester->Segment &&
                parameters->Requesters[j].Id == requester->Id) {
                return OS_EINVALPARAMS;
            }
        }
    }

    for (uint32_t i = parameters->DeviceCount; i < DMA_DOMAIN_MAX_MEMBERS; i++) {
        if (parameters->Devices[i] != 0) {
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Adds the memory windows of the PCI root that covers one requester. A
// window that is already in the list, because another requester sits below
// the same root, is not added again.
static oserr_t
__CollectWindows(
    _InOut_ __DomainCreateWork_t*   work,
    _In_    const OSDmaRequester_t* requester)
{
    struct PciAddressWindow found[DMA_DOMAIN_MAX_RESERVED];
    uint32_t                count;
    oserr_t                 status;

    status = ArchIommuGetPciWindows(
        requester->Segment,
        (uint8_t)(requester->Id >> 8),
        &found[0],
        DMA_DOMAIN_MAX_RESERVED,
        &count
    );
    if (status != OS_EOK) {
        ERROR("__CollectWindows: reading the PCI windows of %u:%04x failed: %u",
              requester->Segment, requester->Id, status);
        return status;
    }

    for (uint32_t i = 0; i < count; i++) {
        bool known = false;

        for (uint32_t j = 0; j < work->WindowCount; j++) {
            if (work->Windows[j].Space == found[i].Space &&
                work->Windows[j].BusBase == found[i].BusBase &&
                work->Windows[j].Length == found[i].Length) {
                known = true;
                break;
            }
        }

        if (known) {
            continue;
        }

        if (work->WindowCount == __DOMAIN_MAX_WINDOWS) {
            ERROR("__CollectWindows: the PCI roots of the domain have more than %u memory windows",
                  __DOMAIN_MAX_WINDOWS);
            return OS_ENOTSUPPORTED;
        }
        work->Windows[work->WindowCount++] = found[i];
    }
    return OS_EOK;
}

// Finds the IOMMU unit and hardware ID of every requester, and collects the
// memory windows of their PCI roots. Every requester must lead to the same
// unit, because one domain is one address space on one unit. limitOut is the
// lowest of the caller's limit and the limit of every route.
static oserr_t
__ResolveRequesters(
    _InOut_ __DomainCreateWork_t* work,
    _Out_   DMAIOMMUUnit_t**      unitOut,
    _Out_   uint64_t*             limitOut)
{
    const OSDmaDomainParameters_t* parameters = &work->Parameters;
    DMAIOMMUUnit_t*                unit = NULL;
    uint64_t                       limit = parameters->AddressLimit;
    oserr_t                        status;

    for (uint32_t i = 0; i < parameters->RequesterCount; i++) {
        const OSDmaRequester_t* requester = &parameters->Requesters[i];
        DMAIOMMURoute_t         route;

        status = ArchIommuResolvePci(requester->Segment, (uint16_t)requester->Id, &route);
        if (status != OS_EOK) {
            WARNING("__ResolveRequesters: %u:%04x has no usable IOMMU route: %u",
                    requester->Segment, requester->Id, status);
            return status;
        }

        if (unit != NULL && route.Unit != unit) {
            WARNING("__ResolveRequesters: %u:%04x is behind another IOMMU unit than the rest of the domain",
                    requester->Segment, requester->Id);
            return OS_ENOTSUPPORTED;
        }

        status = __CollectWindows(work, requester);
        if (status != OS_EOK) {
            return status;
        }

        unit = route.Unit;
        work->HardwareIDs[i] = route.HardwareID;
        if (route.AddressLimit < limit) {
            limit = route.AddressLimit;
        }
    }

    *unitOut = unit;
    *limitOut = limit;
    return OS_EOK;
}

// Removes a domain that its creating call could not finish. If the hardware
// cleanup fails too, the domain stays registered. It keeps its hardware IDs
// reserved until reboot and stays marked as used by this call, so no system
// call can reach it (docs/iommu-patch-4b.md, B4).
static void
__DiscardCreatedDomain(
    _InOut_ DMATranslatedDomain_t** domain,
    _In_    uint64_t                id,
    _In_    oserr_t                 reason)
{
    oserr_t status;

    status = DMATranslatedDomainDestroy(domain);
    if (status != OS_EOK) {
        ERROR("__DiscardCreatedDomain: domain %llu stays until reboot, cleanup after error %u failed: %u",
              (unsigned long long)id, reason, status);
    }
}

// Logs a domain that was created and connected. The boot test
// (testing/virtio_boot.py) reads these lines, so keep the format stable. The
// first line describes the domain. Then one line follows for each requester,
// with the hardware ID it resolved to, and one line for each device. Every
// line names the domain ID, so the lines of one domain can be matched. The
// device address range is the part of the address space that addresses are
// handed out from (Bounds). The limit is the highest device address that any
// member may use.
static void
__LogCreatedDomain(
    _In_ const __DomainCreateWork_t* work,
    _In_ uint64_t                    id,
    _In_ uuid_t                      managerID,
    _In_ const DMAIOMMUUnit_t*       unit)
{
    const OSDmaDomainParameters_t* parameters = &work->Parameters;

    DEBUG("__LogCreatedDomain: domain %llu of manager %u on IOMMU unit %p: device addresses 0x%llx-0x%llx, "
          "limit 0x%llx, requesters %u, devices %u",
          (unsigned long long)id, managerID, (const void*)unit,
          (unsigned long long)work->Layout.Bounds.First, (unsigned long long)work->Layout.Bounds.Last,
          (unsigned long long)work->Layout.AddressLimit,
          parameters->RequesterCount, parameters->DeviceCount);
    
    for (uint32_t i = 0; i < parameters->RequesterCount; i++) {
        DEBUG("__LogCreatedDomain: domain %llu requester %u:%04x has hardware ID 0x%x",
              (unsigned long long)id, parameters->Requesters[i].Segment, parameters->Requesters[i].Id,
              work->HardwareIDs[i]);
    }

    for (uint32_t i = 0; i < parameters->DeviceCount; i++) {
        DEBUG("__LogCreatedDomain: domain %llu serves device %u",
              (unsigned long long)id, parameters->Devices[i]);
    }
}

oserr_t
ScDmaDomainCreate(
    _In_  uuid_t                         managerID,
    _In_  const OSDmaDomainParameters_t* userParameters,
    _Out_ OSDmaDomainId_t*               domainOut)
{
    DMAManager_t*               manager = NULL;
    DMATranslatedDomain_t*      domain = NULL;
    __DomainCreateWork_t*       work;
    DMATranslatedDomainConfig_t config;
    DMAIOMMUUnit_t*             unit;
    OSDmaDomainId_t             id = { 0 };
    uint64_t                    limit;
    oserr_t                     status;
    TRACE("ScDmaDomainCreate(manager=%u)", managerID);

    // 1. Copy and check the request, and take a domain ID. The requester group
    //    of the domain is built from the ID, so it is needed first.
    // 2. Wait for the boot-time start of the IOMMU units.
    // 3. Resolve every requester to a unit and a hardware ID.
    // 4. Create the domain with the address settings of B5.
    // 5. Connect it, so the unit translates for its hardware IDs.
    // 6. Copy the ID out.
    // 7. End this call, so other calls can use the domain.
    // 8. Log the domain, its requesters and its devices.
    // A failure in step 5 or 6 destroys the domain again.
    status = DMAManagerReference(managerID, &manager);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMAManagerReference manager %u failed: %u", managerID, status);
        return status;
    }

    work = kmalloc(sizeof(__DomainCreateWork_t));
    if (work == NULL) {
        ERROR("ScDmaDomainCreate: allocating %u bytes for manager %u failed",
              (unsigned int)sizeof(__DomainCreateWork_t), managerID);
        status = OS_EOOM;
        goto exit;
    }
    memset(work, 0, sizeof(__DomainCreateWork_t));

    status = MemorySpaceCopyFromUser(&work->Parameters, userParameters, sizeof(work->Parameters));
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: MemorySpaceCopyFromUser parameters for manager %u failed: %u",
              managerID, status);
        goto exit;
    }

    status = __ValidateCreateParameters(&work->Parameters);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: invalid request for manager %u", managerID);
        goto exit;
    }

    status = DMAManagerAllocateDomainID(manager, &id.Value);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMAManagerAllocateDomainID manager %u failed: %u", managerID, status);
        goto exit;
    }

    status = DMAIOMMUStartWait();
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: waiting for the IOMMU units of manager %u failed: %u", managerID, status);
        goto exit;
    }

    status = __ResolveRequesters(work, &unit, &limit);
    if (status != OS_EOK) {
        WARNING("ScDmaDomainCreate: domain %llu of manager %u has no usable IOMMU route: %u",
                (unsigned long long)id.Value, managerID, status);
        goto exit;
    }

    status = DMADomainLayoutBuild(id.Value, limit, &work->Windows[0], work->WindowCount, &work->Layout);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMADomainLayoutBuild domain %llu failed: %u",
              (unsigned long long)id.Value, status);
        goto exit;
    }

    config = (DMATranslatedDomainConfig_t) {
        .ID = id.Value,
        .Host = work->Parameters.Host,
        .RequesterGroup = work->Layout.RequesterGroup,
        .CachePolicy = SHMDeviceCacheCoherent,
        .AddressLimit = work->Layout.AddressLimit,
        .HardwareIDs = &work->HardwareIDs[0],
        .HardwareIDCount = work->Parameters.RequesterCount,
        .Devices = &work->Parameters.Devices[0],
        .DeviceCount = work->Parameters.DeviceCount,
        .AddressSpace = {
            .Bounds = work->Layout.Bounds,
            .Granularity = DMA_DOMAIN_GRANULE,
            .Reserved = &work->Layout.Reserved[0],
            .ReservedCount = work->Layout.ReservedCount
        }
    };

    status = DMATranslatedDomainCreate(manager, unit, &config, &domain);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMATranslatedDomainCreate domain %llu failed: %u",
              (unsigned long long)id.Value, status);
        goto exit;
    }

    status = DMATranslatedDomainConnect(domain);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMATranslatedDomainConnect domain %llu failed: %u",
              (unsigned long long)id.Value, status);
        __DiscardCreatedDomain(&domain, id.Value, status);
        goto exit;
    }

    status = MemorySpaceCopyToUser(domainOut, &id, sizeof(id));
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: MemorySpaceCopyToUser domain %llu failed: %u",
              (unsigned long long)id.Value, status);
        __DiscardCreatedDomain(&domain, id.Value, status);
        goto exit;
    }

    status = DMATranslatedDomainEndCall(domain);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMATranslatedDomainEndCall domain %llu failed: %u",
              (unsigned long long)id.Value, status);
        goto exit;
    }
    __LogCreatedDomain(work, id.Value, managerID, unit);

exit:
    kfree(work);
    DMAManagerRelease(&manager);
    return status;
}

oserr_t
ScDmaDomainDestroy(
    _In_ uuid_t                 managerID,
    _In_ const OSDmaDomainId_t* userDomain)
{
    DMAManager_t*          manager = NULL;
    DMATranslatedDomain_t* domain = NULL;
    OSDmaDomainId_t        id;
    oserr_t                status;
    oserr_t                endStatus;
    TRACE("ScDmaDomainDestroy(manager=%u)", managerID);

    status = DMAManagerReference(managerID, &manager);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainDestroy: DMAManagerReference manager %u failed: %u", managerID, status);
        return status;
    }

    // Keep all 64-bit inputs in copied structures on every syscall ABI.
    status = MemorySpaceCopyFromUser(&id, userDomain, sizeof(id));
    if (status != OS_EOK) {
        ERROR("ScDmaDomainDestroy: MemorySpaceCopyFromUser domain for manager %u failed: %u",
              managerID, status);
        goto exit;
    }

    status = DMATranslatedDomainBeginCall(manager, id.Value, &domain);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainDestroy: DMATranslatedDomainBeginCall domain %llu failed: %u",
              (unsigned long long)id.Value, status);
        goto exit;
    }

    // A successful destroy frees the domain, so the call only ends when the
    // domain is still there. The caller may then try again with the same ID.
    status = DMATranslatedDomainDestroy(&domain);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainDestroy: DMATranslatedDomainDestroy domain %llu failed: %u",
              (unsigned long long)id.Value, status);
        endStatus = DMATranslatedDomainEndCall(domain);
        if (endStatus != OS_EOK) {
            ERROR("ScDmaDomainDestroy: DMATranslatedDomainEndCall domain %llu failed: %u",
                  (unsigned long long)id.Value, endStatus);
        }
    }

exit:
    DMAManagerRelease(&manager);
    return status;
}

oserr_t
ScDmaAttachmentRegisterTranslated(
    _In_  uuid_t                                       managerID,
    _In_  const OSDmaTranslatedAttachmentParameters_t* userParameters,
    _Out_ OSDmaAttachmentId_t*                         attachmentOut)
{
    DMAManager_t*                         manager = NULL;
    DMATranslatedDomain_t*                domain = NULL;
    DMAAttachmentRegistration_t*          registration = NULL;
    OSDmaTranslatedAttachmentParameters_t parameters;
    DMATranslatedAttachmentParameters_t   member;
    OSDmaAttachmentId_t                   attachment;
    oserr_t                               status;
    oserr_t                               endStatus;
    TRACE("ScDmaAttachmentRegisterTranslated(manager=%u)", managerID);

    status = DMAManagerReference(managerID, &manager);
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: DMAManagerReference manager %u failed: %u",
              managerID, status);
        return status;
    }

    status = MemorySpaceCopyFromUser(&parameters, userParameters, sizeof(parameters));
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: MemorySpaceCopyFromUser parameters for manager %u failed: %u",
              managerID, status);
        goto exit;
    }

    if (parameters.Version != DMA_ATTACHMENT_VERSION) {
        ERROR("ScDmaAttachmentRegisterTranslated: version %u is not supported", parameters.Version);
        status = OS_EINVALPARAMS;
        goto exit;
    }

    // The call keeps the domain until it ends. This is what lets the domain
    // pointer stay valid while the attachment is prepared and published.
    status = DMATranslatedDomainBeginCall(manager, parameters.Domain.Value, &domain);
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: DMATranslatedDomainBeginCall domain %llu failed: %u",
              (unsigned long long)parameters.Domain.Value, status);
        goto exit;
    }

    member = (DMATranslatedAttachmentParameters_t) {
        .Device = parameters.Device,
        .ResetGroup = parameters.ResetGroup,
        .AddressLimit = parameters.AddressLimit
    };
    status = DMAManagerPrepareTranslatedAttachment(manager, domain, &member, &registration, &attachment);
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: DMAManagerPrepareTranslatedAttachment device %u, domain %llu failed: %u",
              parameters.Device, (unsigned long long)parameters.Domain.Value, status);
        goto end;
    }

    // As for direct attachments, UpdateLock stays held while the ID is copied
    // out, and publication only happens after the copy succeeded.
    status = MemorySpaceCopyToUser(attachmentOut, &attachment, sizeof(attachment));
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: MemorySpaceCopyToUser attachment %llu failed: %u",
              (unsigned long long)attachment.Value, status);
        DMAManagerCancelAttachment(&registration);
        goto end;
    }

    status = DMAManagerPublishAttachment(&registration);
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: DMAManagerPublishAttachment attachment %llu failed: %u",
              (unsigned long long)attachment.Value, status);
        DMAManagerCancelAttachment(&registration);
    }

end:
    endStatus = DMATranslatedDomainEndCall(domain);
    if (endStatus != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: DMATranslatedDomainEndCall domain %llu failed: %u",
              (unsigned long long)parameters.Domain.Value, endStatus);
        if (status == OS_EOK) {
            status = endStatus;
        }
    }

exit:
    DMAManagerRelease(&manager);
    return status;
}
