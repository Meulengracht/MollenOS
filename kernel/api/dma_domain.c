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
 * requester, and picks the address settings of the domain (B5). The device
 * manager passes the memory windows of the PCI roots, which the address
 * settings keep out of use. The device addresses that the IOMMU unit never
 * translates are kept out too. The kernel also maps the interrupt doorbell that
 * each requester writes its message interrupts to. The architecture names
 * the doorbell pages, so no caller can make a domain map a page of its choice.
 */

//#define __TRACE

#include <arch/interrupts.h>
#include <debug.h>
#include <dma/attachment.h>
#include <dma/iommu.h>
#include <heap.h>
#include <memoryspace.h>
#include <string.h>

#include "../memory/dma/domain.h"
#include "../memory/dma/domain_layout.h"

// The parts of a PCI requester ID: the bus number starts at bit 8, and the low
// byte holds the device number (bits 7:3) and the function number (bits 2:0).
#define __PCI_REQUESTER_BUS_SHIFT     8
#define __PCI_REQUESTER_FUNCTION_MASK 0xFFU

// Working memory of one DmaDomainCreate call. It is too large for the kernel
// stack, so it is allocated for the call.
// Parameters:  the copy of the caller's request, with the memory windows of
//              the PCI roots.
// HardwareIDs: the hardware ID of each requester, in request order.
// Layout:      the address settings that the domain is created with.
// DoorbellPages and DoorbellPageCount: the distinct doorbell pages that the
// requesters write their message interrupts to.
typedef struct __DomainCreateWork {
    OSDmaDomainParameters_t   Parameters;
    uint32_t                  HardwareIDs[DMA_DOMAIN_MAX_MEMBERS];
    enum SHMDeviceCachePolicy CachePolicy;
    DMADomainLayout_t         Layout;
    uint64_t                  DoorbellPages[DMA_DOMAIN_MAX_MEMBERS];
    uint32_t                  DoorbellPageCount;
} __DomainCreateWork_t;

// Checks the parts of a create request that the domain code does not check
// itself. Duplicate or invalid devices and an invalid host are refused when
// the domain is created. The requesters are checked by __ValidateRequesters
// and the memory windows by __ValidateWindows. Unused entries must be zero, so
// a later version can give them a meaning.
static oserr_t
__ValidateCreateParameters(
    _In_ const OSDmaDomainParameters_t* parameters)
{
    if (parameters->Version != DMA_ATTACHMENT_VERSION || parameters->Flags != 0 ||
        parameters->RequesterCount == 0 || parameters->RequesterCount > DMA_DOMAIN_MAX_MEMBERS ||
        parameters->DeviceCount == 0 || parameters->DeviceCount > DMA_DOMAIN_MAX_MEMBERS) {
        return OS_EINVALPARAMS;
    }

    if (parameters->Requesters[0].Kind == DMA_REQUESTER_DEVICE_TREE && parameters->WindowCount != 0) {
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = parameters->DeviceCount; i < DMA_DOMAIN_MAX_MEMBERS; i++) {
        if (parameters->Devices[i] != 0) {
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Tells whether a requester carries no PCI path: the root bus, the length and
// every step are zero.
static bool
__PciPathIsEmpty(
    _In_ const OSDmaRequester_t* requester)
{
    if (requester->RootBus != 0 || requester->PathLength != 0) {
        return false;
    }

    for (uint32_t i = 0; i < DMA_PCI_PATH_MAX; i++) {
        if (requester->Path[i] != 0) {
            return false;
        }
    }
    return true;
}

// Returns why the path of a PCI requester is refused, or NULL if it is valid.
// The kernel does not know the bridges, so it can only check that the path
// fits the requester ID. The last step is the function itself. A function
// with one step has no bridge above it, so it is on the root bus. A function
// behind a bridge is on another bus.
static const char*
__PciPathProblem(
    _In_ const OSDmaRequester_t* requester)
{
    uint32_t bus = requester->Id >> __PCI_REQUESTER_BUS_SHIFT;
    uint32_t function = requester->Id & __PCI_REQUESTER_FUNCTION_MASK;

    if (requester->PathLength == 0) {
        return "it has no path";
    }

    if (requester->PathLength > DMA_PCI_PATH_MAX) {
        return "its path is too long";
    }

    for (uint32_t i = requester->PathLength; i < DMA_PCI_PATH_MAX; i++) {
        if (requester->Path[i] != 0) {
            return "an unused path step is not zero";
        }
    }

    if (requester->Path[requester->PathLength - 1] != function) {
        return "its path does not end at the function";
    }

    if (requester->PathLength == 1 && requester->RootBus != bus) {
        return "its path has no bridge but starts on another bus";
    }

    if (requester->PathLength > 1 && requester->RootBus == bus) {
        return "its path has a bridge but starts on the bus of the function";
    }
    return NULL;
}

// Returns why the requester at index is refused, or NULL if it is valid.
// Entries from RequesterCount on are unused and must be zero. All used entries
// have the kind of the first one. A PCI requester has a 16-bit requester ID
// and a path. A Device Tree requester has a valid phandle, no segment and no
// path. An entry with the segment and ID of an earlier one is refused.
static const char*
__RequesterProblem(
    _In_ const OSDmaDomainParameters_t* parameters,
    _In_ uint32_t                       index)
{
    const OSDmaRequester_t* requester = &parameters->Requesters[index];
    const char*             problem;

    if (requester->Reserved[0] != 0 || requester->Reserved[1] != 0) {
        return "a reserved byte is not zero";
    }

    if (index >= parameters->RequesterCount) {
        if (requester->Kind != 0 || requester->Segment != 0 ||
            requester->Id != 0 || !__PciPathIsEmpty(requester)) {
            return "an unused entry is not zero";
        }
        return NULL;
    }

    if (requester->Kind != DMA_REQUESTER_PCI && requester->Kind != DMA_REQUESTER_DEVICE_TREE) {
        return "its kind is unknown";
    }

    if (requester->Kind != parameters->Requesters[0].Kind) {
        return "its kind differs from the first requester";
    }

    if (requester->Kind == DMA_REQUESTER_PCI) {
        if (requester->Id > UINT16_MAX) {
            return "its requester ID is wider than 16 bits";
        }

        problem = __PciPathProblem(requester);
        if (problem != NULL) {
            return problem;
        }
    } else {
        if (requester->Segment != 0) {
            return "a Device Tree node cannot have a segment";
        }

        if (requester->Id == 0 || requester->Id == UINT32_MAX) {
            return "its phandle is invalid";
        }

        if (!__PciPathIsEmpty(requester)) {
            return "a Device Tree node cannot have a PCI path";
        }
    }

    for (uint32_t i = 0; i < index; i++) {
        if (parameters->Requesters[i].Segment == requester->Segment &&
            parameters->Requesters[i].Id == requester->Id) {
            return "it repeats an earlier entry";
        }
    }
    return NULL;
}

// Checks every requester entry of a create request, the unused ones included.
// Call after __ValidateCreateParameters, which checks RequesterCount. A
// refused requester is logged here, with one line that names the entry and the
// reason.
static oserr_t
__ValidateRequesters(
    _In_ const OSDmaDomainParameters_t* parameters,
    _In_ uuid_t                         managerID)
{
    for (uint32_t i = 0; i < DMA_DOMAIN_MAX_MEMBERS; i++) {
        const OSDmaRequester_t* requester = &parameters->Requesters[i];
        const char*             problem = __RequesterProblem(parameters, i);

        if (problem != NULL) {
            ERROR("__ValidateRequesters: requester %u of manager %u is refused, %s: kind %u, segment %u, "
                  "ID 0x%x, root bus 0x%x, path of %u steps",
                  i, managerID, problem, requester->Kind, requester->Segment, requester->Id,
                  requester->RootBus, requester->PathLength);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Tells whether two windows are equal in every field.
static bool
__WindowsEqual(
    _In_ const struct PciAddressWindow* first,
    _In_ const struct PciAddressWindow* second)
{
    return first->Space == second->Space && first->Attributes == second->Attributes &&
        first->BusBase == second->BusBase && first->PhysicalBase == second->PhysicalBase &&
        first->Length == second->Length;
}

// Returns why the window at index is refused, or NULL if it is valid. Entries
// from WindowCount on are unused and must be zero. A used entry must be a
// memory window with no attribute other than PCI_WINDOW_PREFETCHABLE. It must
// have a nonzero length and must not wrap past the end of the address space,
// on the bus side or the CPU side. An entry that equals an earlier one is
// refused: the device manager sends each window once, so a repeat means its
// list is wrong, and a wrong list may also miss a window.
static const char*
__WindowProblem(
    _In_ const OSDmaDomainParameters_t* parameters,
    _In_ uint32_t                       index)
{
    const struct PciAddressWindow* window = &parameters->Windows[index];

    if (index >= parameters->WindowCount) {
        if (window->Space != 0 || window->Attributes != 0 || window->BusBase != 0 ||
            window->PhysicalBase != 0 || window->Length != 0) {
            return "an unused entry is not zero";
        }
        return NULL;
    }

    if (window->Space != PciAddressMemory32 && window->Space != PciAddressMemory64) {
        return "it is not a memory window";
    }

    if ((window->Attributes & ~PCI_WINDOW_PREFETCHABLE) != 0) {
        return "it has unknown attributes";
    }

    if (window->Length == 0) {
        return "its length is zero";
    }

    if (window->Length - 1 > UINT64_MAX - window->BusBase) {
        return "it wraps past the end of the bus addresses";
    }

    if (window->Length - 1 > UINT64_MAX - window->PhysicalBase) {
        return "it wraps past the end of the CPU addresses";
    }

    for (uint32_t i = 0; i < index; i++) {
        if (__WindowsEqual(&parameters->Windows[i], window)) {
            return "it repeats an earlier entry";
        }
    }
    return NULL;
}

// Checks the memory windows of a create request. The kernel cannot look the
// windows up, so it checks every entry of the copied request before the
// layout uses them. A refused list is logged here, with one line that names
// the count or the entry.
static oserr_t
__ValidateWindows(
    _In_ const OSDmaDomainParameters_t* parameters,
    _In_ uuid_t                         managerID)
{
    if (parameters->WindowCount > DMA_DOMAIN_MAX_WINDOWS) {
        ERROR("__ValidateWindows: manager %u lists %u windows, at most %u are allowed",
              managerID, parameters->WindowCount, DMA_DOMAIN_MAX_WINDOWS);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < DMA_DOMAIN_MAX_WINDOWS; i++) {
        const struct PciAddressWindow* window = &parameters->Windows[i];
        const char*                    problem = __WindowProblem(parameters, i);

        if (problem != NULL) {
            ERROR("__ValidateWindows: window %u of manager %u is refused, %s: space %u, attributes 0x%x, "
                  "bus 0x%llx, CPU 0x%llx, length 0x%llx",
                  i, managerID, problem, window->Space, window->Attributes,
                  (unsigned long long)window->BusBase, (unsigned long long)window->PhysicalBase,
                  (unsigned long long)window->Length);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Finds the IOMMU unit and hardware ID of every requester. Every requester
// must lead to the same unit, because one domain is one address space on one
// unit. limitOut is the lowest of the caller's limit and the limit of every
// route.
static oserr_t
__ResolveRequesters(
    _InOut_ __DomainCreateWork_t* work,
    _Out_   DMAIOMMUUnit_t**      unitOut,
    _Out_   uint64_t*             limitOut)
{
    const OSDmaDomainParameters_t* parameters = &work->Parameters;
    DMAIOMMUUnit_t*                unit = NULL;
    enum SHMDeviceCachePolicy      cachePolicy = SHMDeviceCacheUnknown;
    uint64_t                       limit = parameters->AddressLimit;
    oserr_t                        status;

    for (uint32_t i = 0; i < parameters->RequesterCount; i++) {
        const OSDmaRequester_t* requester = &parameters->Requesters[i];
        DMAIOMMURoute_t         route;

        if (requester->Kind == DMA_REQUESTER_PCI) {
            status = ArchIommuResolvePci(requester, &route);
        } else {
            status = ArchIommuResolveDeviceTree(requester->Id, &route);
        }
        if (status != OS_EOK) {
            WARNING("__ResolveRequesters: kind %u requester %u:%x has no usable IOMMU route: %u",
                    requester->Kind, requester->Segment, requester->Id, status);
            return status;
        }

        if (route.CachePolicy != SHMDeviceCacheCoherent &&
            route.CachePolicy != SHMDeviceCacheNonCoherent) {
            WARNING("__ResolveRequesters: kind %u requester %u:%x has unknown cache policy %u",
                    requester->Kind, requester->Segment, requester->Id, (uint32_t)route.CachePolicy);
            return OS_ENOTSUPPORTED;
        }

        if (unit != NULL && route.Unit != unit) {
            WARNING("__ResolveRequesters: %u:%04x is behind another IOMMU unit than the rest of the domain",
                    requester->Segment, requester->Id);
            return OS_ENOTSUPPORTED;
        }

        if (cachePolicy != SHMDeviceCacheUnknown && route.CachePolicy != cachePolicy) {
            WARNING("__ResolveRequesters: kind %u requester %u:%x cache policy %u disagrees with %u",
                    requester->Kind, requester->Segment, requester->Id,
                    (uint32_t)route.CachePolicy, (uint32_t)cachePolicy);
            return OS_ENOTSUPPORTED;
        }

        unit = route.Unit;
        cachePolicy = route.CachePolicy;
        work->HardwareIDs[i] = route.HardwareID;
        if (route.AddressLimit < limit) {
            limit = route.AddressLimit;
        }
    }

    work->CachePolicy = cachePolicy;
    *unitOut = unit;
    *limitOut = limit;
    return OS_EOK;
}

// Adds a page to the doorbell pages of the domain, unless it is there already.
// Requesters that write to the same doorbell share one mapping.
static void
__AddDoorbellPage(
    _InOut_ __DomainCreateWork_t* work,
    _In_    uint64_t              page)
{
    for (uint32_t i = 0; i < work->DoorbellPageCount; i++) {
        if (work->DoorbellPages[i] == page) {
            return;
        }
    }
    work->DoorbellPages[work->DoorbellPageCount++] = page;
}

// Asks the architecture for the doorbell page of every requester. A
// requester whose messages reach no doorbell the kernel knows (for example
// on x86, or when no ITS is ready) needs no mapping and is skipped.
static oserr_t
__FindDoorbellPages(
    _InOut_ __DomainCreateWork_t* work,
    _In_    uint64_t              id)
{
    const OSDmaDomainParameters_t* parameters = &work->Parameters;
    uint64_t                       page;
    oserr_t                        status;

    for (uint32_t i = 0; i < parameters->RequesterCount; i++) {
        const OSDmaRequester_t* requester = &parameters->Requesters[i];

        if (requester->Kind != DMA_REQUESTER_PCI) {
            continue;
        }

        status = ArchInterruptGetPciDoorbellPage(requester->Segment, (uint16_t)requester->Id, &page);
        if (status == OS_ENOTSUPPORTED) {
            TRACE("__FindDoorbellPages: domain %llu requester %u:%04x writes to no doorbell to map",
                  (unsigned long long)id, requester->Segment, requester->Id);
            continue;
        } else if (status != OS_EOK) {
            ERROR("__FindDoorbellPages: domain %llu requester %u:%04x: ArchInterruptGetPciDoorbellPage failed: %u",
                  (unsigned long long)id, requester->Segment, requester->Id, status);
            return status;
        }
        __AddDoorbellPage(work, page);
    }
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
// member may use. Windows is the number of PCI root memory windows that the
// device manager passed, before they were cut to the range and merged.
static void
__LogCreatedDomain(
    _In_ const __DomainCreateWork_t* work,
    _In_ uint64_t                    id,
    _In_ uuid_t                      managerID,
    _In_ const DMAIOMMUUnit_t*       unit)
{
    const OSDmaDomainParameters_t* parameters = &work->Parameters;

    DEBUG("__LogCreatedDomain: domain %llu of manager %u on IOMMU unit %p: device addresses 0x%llx-0x%llx, "
          "limit 0x%llx, requesters %u, devices %u, windows %u",
          (unsigned long long)id, managerID, (const void*)unit,
          (unsigned long long)work->Layout.Bounds.First, (unsigned long long)work->Layout.Bounds.Last,
          (unsigned long long)work->Layout.AddressLimit,
          parameters->RequesterCount, parameters->DeviceCount, parameters->WindowCount);
    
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
    DMAManager_t*                  manager = NULL;
    DMATranslatedDomain_t*         domain = NULL;
    __DomainCreateWork_t*          work;
    DMATranslatedDomainConfig_t    config;
    DMAIOMMUUnit_t*                unit;
    const DMAIOMMUReservedRange_t* unitRanges;
    uint32_t                       unitRangeCount;
    OSDmaDomainId_t                id = { 0 };
    uint64_t                       limit;
    oserr_t                        status;
    TRACE("ScDmaDomainCreate(manager=%u)", managerID);

    // 1. Copy the request once and check it, the memory windows included, and
    //    take a domain ID. The requester group of the domain is built from
    //    the ID, so it is needed first.
    // 2. Wait for the boot-time start of the IOMMU units.
    // 3. Resolve every requester to a unit and a hardware ID, and find the
    //    doorbell page each requester writes its message interrupts to.
    // 4. Create the domain with the address settings of B5, which keep the
    //    passed memory windows and the reserved ranges of the unit out of use.
    // 5. Map the doorbell pages, before any device can write through the
    //    domain.
    // 6. Connect it, so the unit translates for its hardware IDs.
    // 7. Copy the ID out.
    // 8. End this call, so other calls can use the domain.
    // 9. Log the domain, its requesters and its devices.
    // A failure in step 5, 6 or 7 destroys the domain again.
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

    // __ValidateRequesters logs the entry that it refuses.
    status = __ValidateRequesters(&work->Parameters, managerID);
    if (status != OS_EOK) {
        goto exit;
    }

    // __ValidateWindows logs the count or the entry that it refuses.
    status = __ValidateWindows(&work->Parameters, managerID);
    if (status != OS_EOK) {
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

    // __FindDoorbellPages logs the requester whose lookup failed.
    status = __FindDoorbellPages(work, id.Value);
    if (status != OS_EOK) {
        goto exit;
    }

    status = DMAIOMMUUnitGetReservedRanges(unit, &unitRanges, &unitRangeCount);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMAIOMMUUnitGetReservedRanges domain %llu failed: %u",
              (unsigned long long)id.Value, status);
        goto exit;
    }

    status = DMADomainLayoutBuild(
        id.Value,
        limit,
        &work->Parameters.Windows[0],
        work->Parameters.WindowCount,
        unitRanges,
        unitRangeCount,
        &work->Layout
    );
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMADomainLayoutBuild domain %llu failed: %u",
              (unsigned long long)id.Value, status);
        goto exit;
    }

    config = (DMATranslatedDomainConfig_t) {
        .ID = id.Value,
        .Host = work->Parameters.Host,
        .RequesterGroup = work->Layout.RequesterGroup,
        .CachePolicy = work->CachePolicy,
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

    status = DMATranslatedDomainMapDoorbells(domain, &work->DoorbellPages[0], work->DoorbellPageCount);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMATranslatedDomainMapDoorbells domain %llu, %u pages failed: %u",
              (unsigned long long)id.Value, work->DoorbellPageCount, status);
        __DiscardCreatedDomain(&domain, id.Value, status);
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
