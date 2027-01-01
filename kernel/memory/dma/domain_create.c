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
 * High-level orchestration for translated DMA domain creation, publication,
 * cancellation, and destruction. Validates domain parameters, waits for IOMMU
 * unit startup, resolves requester routes, builds domain address layouts, maps
 * interrupt doorbells and firmware reserved memory, and connects hardware IDs.
 */

//#define __TRACE

#include <debug.h>
#include <arch/iommu.h>
#include <dma/iommu.h>
#include <heap.h>
#include <interrupts/controller.h>
#include <string.h>

#include "domain_layout.h"
#include "domain_internal.h"

// The parts of a PCI requester ID: the bus number starts at bit 8, and the low
// byte holds the device number (bits 7:3) and the function number (bits 2:0).
#define __PCI_REQUESTER_BUS_SHIFT     8
#define __PCI_REQUESTER_FUNCTION_MASK 0xFFU

// Working memory of one domain creation call. Too large for the kernel stack,
// so it is allocated inside DMADomainRegistration_t for the duration of
// Prepare -> Publish/Cancel.
typedef struct __DomainCreateWork {
    OSDmaDomainParameters_t   Parameters;
    uint32_t                  HardwareIDs[DMA_MANAGER_MAX_ATTACHMENTS];
    uint32_t                  HardwareIDCount;
    // Per-requester hardware IDs preserved in request order for logging,
    // because Device Tree requesters behind a single unit may share one ID.
    uint32_t                  RequesterHardwareIDs[DMA_DOMAIN_MAX_MEMBERS];
    enum SHMDeviceCachePolicy CachePolicy;
    DMADomainLayout_t         Layout;
    uint64_t                  DoorbellPages[DMA_DOMAIN_MAX_MEMBERS];
    uint32_t                  DoorbellPageCount;
    DMAIOMMUReservedRange_t   FirmwareRanges[DMA_DOMAIN_MAX_RESERVED];
    uint32_t                  FirmwareRangeCount;
} __DomainCreateWork_t;

/**
 * @brief Prepared translated domain waiting for its ID to be copied to user space.
 */
struct DMADomainRegistration {
    DMATranslatedDomain_t* Domain;
    DMAIOMMUUnit_t*        Unit;
    uuid_t                 ManagerID;
    uint64_t               ID;
    __DomainCreateWork_t   Work;
};

// Checks the parts of a create request that the domain code does not check
// itself. Duplicate or invalid devices and an invalid host are refused when
// the domain is created. The requesters are checked by __ValidateRequesters
// and the memory windows by __ValidateWindows. Unused entries must be zero, so
// a later version can give them a meaning.
// Tells whether every byte of AcpiPath is zero.
static bool
__AcpiPathIsEmpty(
    _In_ const OSDmaDomainParameters_t* parameters)
{
    for (uint32_t i = 0; i < DMA_ACPI_PATH_MAX; i++) {
        if (parameters->AcpiPath[i] != 0) {
            return false;
        }
    }
    return true;
}

// Tells whether AcpiPath holds a non-empty NUL-terminated absolute ACPI path
// starting with '\\' with zeroed trailing bytes.
static bool
__AcpiPathIsValid(
    _In_ const OSDmaDomainParameters_t* parameters)
{
    uint32_t length = 0;

    if (parameters->AcpiPath[0] != '\\') {
        return false;
    }

    while (length < DMA_ACPI_PATH_MAX && parameters->AcpiPath[length] != '\0') {
        length++;
    }

    if (length == 0 || length >= DMA_ACPI_PATH_MAX) {
        return false;
    }

    for (uint32_t i = length + 1; i < DMA_ACPI_PATH_MAX; i++) {
        if (parameters->AcpiPath[i] != '\0') {
            return false;
        }
    }
    return true;
}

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

    if (parameters->Requesters[0].Kind == DMA_REQUESTER_ACPI) {
        if (parameters->RequesterCount != 1 || parameters->WindowCount != 0 ||
            !__AcpiPathIsValid(parameters)) {
            return OS_EINVALPARAMS;
        }
    } else if (!__AcpiPathIsEmpty(parameters)) {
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

    if (requester->Kind != DMA_REQUESTER_PCI &&
        requester->Kind != DMA_REQUESTER_DEVICE_TREE &&
        requester->Kind != DMA_REQUESTER_ACPI) {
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
    } else if (requester->Kind == DMA_REQUESTER_ACPI) {
        if (requester->Segment != 0) {
            return "an ACPI device cannot have a segment";
        }

        if (requester->Id != 0) {
            return "an ACPI device cannot have a numeric requester ID";
        }

        if (!__PciPathIsEmpty(requester)) {
            return "an ACPI device cannot have a PCI path";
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
// Appends hardwareID to work->HardwareIDs unless it is already recorded.
// Used only for Device Tree requesters, where multiple devices behind one
// #iommu-cells = <0> unit legitimately share hardware ID 0.
static void
__AddUniqueHardwareID(
    _InOut_ __DomainCreateWork_t* work,
    _In_    uint32_t              hardwareID)
{
    for (uint32_t i = 0; i < work->HardwareIDCount; i++) {
        if (work->HardwareIDs[i] == hardwareID) {
            return;
        }
    }
    work->HardwareIDs[work->HardwareIDCount++] = hardwareID;
}

static oserr_t
__ResolveRequesters(
    _InOut_ __DomainCreateWork_t* work,
    _Out_   DMAIOMMUUnit_t**      unitOut,
    _Out_   uint64_t*             addressBaseOut,
    _Out_   uint64_t*             limitOut)
{
    const OSDmaDomainParameters_t* parameters = &work->Parameters;
    DMAIOMMUUnit_t*                unit = NULL;
    enum SHMDeviceCachePolicy      cachePolicy = SHMDeviceCacheUnknown;
    uint64_t                       addressBase = 0;
    uint64_t                       limit = parameters->AddressLimit;
    oserr_t                        status;

    if (parameters->Requesters[0].Kind == DMA_REQUESTER_ACPI) {
        uint32_t hardwareIDCount = 0;
        uint64_t routeLimit = 0;

        status = ArchIommuResolveAcpiDomain(
            parameters->AcpiPath,
            &unit,
            &work->HardwareIDs[0],
            DMA_MANAGER_MAX_ATTACHMENTS,
            &hardwareIDCount,
            &cachePolicy,
            &routeLimit
        );
        if (status != OS_EOK) {
            WARNING("__ResolveRequesters: ACPI device %s has no usable IOMMU route: %u",
                    parameters->AcpiPath, status);
            return status;
        }

        if (hardwareIDCount == 0 || hardwareIDCount > DMA_MANAGER_MAX_ATTACHMENTS) {
            WARNING("__ResolveRequesters: ACPI device %s returned invalid hardware ID count %u",
                    parameters->AcpiPath, hardwareIDCount);
            return OS_ENOTSUPPORTED;
        }

        if (cachePolicy != SHMDeviceCacheCoherent &&
            cachePolicy != SHMDeviceCacheNonCoherent) {
            WARNING("__ResolveRequesters: ACPI device %s has unknown cache policy %u",
                    parameters->AcpiPath, (uint32_t)cachePolicy);
            return OS_ENOTSUPPORTED;
        }

        if (routeLimit < limit) {
            limit = routeLimit;
        }
        work->HardwareIDCount = hardwareIDCount;
        work->CachePolicy = cachePolicy;
        *unitOut = unit;
        *addressBaseOut = 0;
        *limitOut = limit;
        return OS_EOK;
    }

    work->HardwareIDCount = 0;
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

        if (unit != NULL && route.AddressBase != addressBase) {
            WARNING("__ResolveRequesters: kind %u requester %u:%x address base 0x%llx disagrees with 0x%llx",
                    requester->Kind, requester->Segment, requester->Id,
                    (unsigned long long)route.AddressBase, (unsigned long long)addressBase);
            return OS_ENOTSUPPORTED;
        }

        unit = route.Unit;
        cachePolicy = route.CachePolicy;
        addressBase = route.AddressBase;
        work->RequesterHardwareIDs[i] = route.HardwareID;
        // Keep duplicate PCI hardware IDs so domain creation rejects them.
        // Device Tree devices behind one #iommu-cells = <0> unit share ID 0.
        if (requester->Kind == DMA_REQUESTER_DEVICE_TREE) {
            __AddUniqueHardwareID(work, route.HardwareID);
        } else {
            work->HardwareIDs[work->HardwareIDCount++] = route.HardwareID;
        }
        if (route.AddressLimit < limit) {
            limit = route.AddressLimit;
        }
    }

    work->CachePolicy = cachePolicy;
    *unitOut = unit;
    *addressBaseOut = addressBase;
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

// Asks the interrupt code for the doorbell page of every requester. A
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

        status = InterruptPciMessageGetDoorbellPage(requester->Segment, (uint16_t)requester->Id, &page);
        if (status == OS_ENOTSUPPORTED) {
            TRACE("__FindDoorbellPages: domain %llu requester %u:%04x writes to no doorbell to map",
                  (unsigned long long)id, requester->Segment, requester->Id);
            continue;
        } else if (status != OS_EOK) {
            ERROR("__FindDoorbellPages: domain %llu requester %u:%04x: InterruptPciMessageGetDoorbellPage failed: %u",
                  (unsigned long long)id, requester->Segment, requester->Id, status);
            return status;
        }
        __AddDoorbellPage(work, page);
    }
    return OS_EOK;
}

// Tells whether two ranges share an address or follow each other directly.
static bool
__RangesOverlapOrTouch(
    _In_ const DMAIOMMUReservedRange_t* first,
    _In_ const DMAIOMMUReservedRange_t* second)
{
    // Subtracting instead of adding one keeps a range that ends at UINT64_MAX
    // from wrapping.
    if (first->First > second->Last) {
        return first->First - second->Last == 1;
    }

    if (second->First > first->Last) {
        return second->First - first->Last == 1;
    }
    return true;
}

// Adds a range to the firmware ranges of the domain. Every range that it
// overlaps or touches is taken into it first, so two functions that name the
// same memory share one mapping. The ranges in the list never overlap or touch
// each other, so taking in one of them cannot make the range reach another one
// that it did not reach before. Returns OS_ENOTSUPPORTED if the list is full.
static oserr_t
__AddFirmwareRange(
    _InOut_ __DomainCreateWork_t*   work,
    _In_    DMAIOMMUReservedRange_t range)
{
    uint32_t i = 0;

    while (i < work->FirmwareRangeCount) {
        DMAIOMMUReservedRange_t* entry = &work->FirmwareRanges[i];

        if (!__RangesOverlapOrTouch(entry, &range)) {
            i++;
            continue;
        }

        // The last entry moves into the free place, so i stays where it is. The
        // order of the list has no meaning.
        range.First = entry->First < range.First ? entry->First : range.First;
        range.Last = entry->Last > range.Last ? entry->Last : range.Last;
        work->FirmwareRangeCount--;
        *entry = work->FirmwareRanges[work->FirmwareRangeCount];
    }

    if (work->FirmwareRangeCount == DMA_DOMAIN_MAX_RESERVED) {
        return OS_ENOTSUPPORTED;
    }
    work->FirmwareRanges[work->FirmwareRangeCount++] = range;
    return OS_EOK;
}

// Asks the architecture for the memory that firmware keeps in use through each
// requester. Every requester was resolved to a started unit before, so without
// a mapping the unit would refuse the device at that memory. A failure refuses
// the domain and is logged here, with one line that names the requester.
static oserr_t
__FindFirmwareRanges(
    _InOut_ __DomainCreateWork_t* work,
    _In_    uint64_t              id)
{
    const OSDmaDomainParameters_t* parameters = &work->Parameters;
    DMAIOMMUReservedRange_t        ranges[DMA_IOMMU_MAX_FIRMWARE_RANGES];
    uint32_t                       rangeCount;
    oserr_t                        status;

    for (uint32_t i = 0; i < parameters->RequesterCount; i++) {
        const OSDmaRequester_t* requester = &parameters->Requesters[i];

        status = ArchIommuGetReservedMemory(
            requester,
            &ranges[0],
            DMA_IOMMU_MAX_FIRMWARE_RANGES,
            &rangeCount
        );
        if (status != OS_EOK) {
            ERROR("__FindFirmwareRanges: domain %llu kind %u requester %u:%x: ArchIommuGetReservedMemory failed: %u",
                  (unsigned long long)id, requester->Kind, requester->Segment, requester->Id, status);
            return status;
        }

        for (uint32_t j = 0; j < rangeCount; j++) {
            status = __AddFirmwareRange(work, ranges[j]);
            if (status != OS_EOK) {
                ERROR("__FindFirmwareRanges: domain %llu kind %u requester %u:%x: more than %u ranges of "
                      "firmware memory: %u",
                      (unsigned long long)id, requester->Kind, requester->Segment, requester->Id,
                      DMA_DOMAIN_MAX_RESERVED, status);
                return status;
            }
        }
    }
    return OS_EOK;
}

// Removes a domain that its creating call could not finish. If the hardware
// cleanup fails too, the domain stays registered. It keeps its hardware IDs
// reserved until reboot and stays marked as used by this call, so no system
// call can reach it.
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

    if (parameters->Requesters[0].Kind == DMA_REQUESTER_ACPI) {
        for (uint32_t i = 0; i < work->HardwareIDCount; i++) {
            DEBUG("__LogCreatedDomain: domain %llu ACPI %s has hardware ID 0x%x",
                  (unsigned long long)id, parameters->AcpiPath, work->HardwareIDs[i]);
        }
    } else {
        for (uint32_t i = 0; i < parameters->RequesterCount; i++) {
            DEBUG("__LogCreatedDomain: domain %llu requester %u:%04x has hardware ID 0x%x",
                  (unsigned long long)id, parameters->Requesters[i].Segment, parameters->Requesters[i].Id,
                  work->RequesterHardwareIDs[i]);
        }
    }

    for (uint32_t i = 0; i < parameters->DeviceCount; i++) {
        DEBUG("__LogCreatedDomain: domain %llu serves device %u",
              (unsigned long long)id, parameters->Devices[i]);
    }
}

// Validates the domain creation request, allocates a domain ID, waits for boot
// IOMMU units, resolves every requester route, and builds the IOVA address
// layout. On success, registration->ID and registration->Unit are filled in.
static oserr_t
__ValidateAndResolveDomain(
    _In_    DMAManager_t*            manager,
    _InOut_ DMADomainRegistration_t* registration)
{
    __DomainCreateWork_t*          work = &registration->Work;
    DMAIOMMUUnit_t*                unit = NULL;
    const DMAIOMMUReservedRange_t* unitRanges;
    uint32_t                       unitRangeCount;
    uint64_t                       domainID = 0;
    uint64_t                       addressBase = 0;
    uint64_t                       limit;
    oserr_t                        status;

    status = __ValidateCreateParameters(&work->Parameters);
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareDomain: invalid request for manager %u", manager->ID);
        return status;
    }

    // __ValidateRequesters logs the entry that it refuses.
    status = __ValidateRequesters(&work->Parameters, manager->ID);
    if (status != OS_EOK) {
        return status;
    }

    // __ValidateWindows logs the count or the entry that it refuses.
    status = __ValidateWindows(&work->Parameters, manager->ID);
    if (status != OS_EOK) {
        return status;
    }

    status = DMAManagerAllocateDomainID(manager, &domainID);
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareDomain: DMAManagerAllocateDomainID manager %u failed: %u",
              manager->ID, status);
        return status;
    }
    registration->ID = domainID;

    status = DMAIOMMUStartWait();
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareDomain: waiting for the IOMMU units of manager %u failed: %u",
              manager->ID, status);
        return status;
    }

    status = __ResolveRequesters(work, &unit, &addressBase, &limit);
    if (status != OS_EOK) {
        WARNING("DMAManagerPrepareDomain: domain %llu of manager %u has no usable IOMMU route: %u",
                (unsigned long long)domainID, manager->ID, status);
        return status;
    }
    registration->Unit = unit;

    // __FindDoorbellPages logs the requester whose lookup failed.
    status = __FindDoorbellPages(work, domainID);
    if (status != OS_EOK) {
        return status;
    }

    // __FindFirmwareRanges logs the requester that it refuses.
    status = __FindFirmwareRanges(work, domainID);
    if (status != OS_EOK) {
        return status;
    }

    status = DMAIOMMUUnitGetReservedRanges(unit, &unitRanges, &unitRangeCount);
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareDomain: DMAIOMMUUnitGetReservedRanges domain %llu failed: %u",
              (unsigned long long)domainID, status);
        return status;
    }

    status = DMADomainLayoutBuild(
        domainID,
        addressBase,
        limit,
        &work->Parameters.Windows[0],
        work->Parameters.WindowCount,
        unitRanges,
        unitRangeCount,
        &work->FirmwareRanges[0],
        work->FirmwareRangeCount,
        &work->Layout
    );
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareDomain: DMADomainLayoutBuild domain %llu failed: %u",
              (unsigned long long)domainID, status);
        return status;
    }

    return OS_EOK;
}

// Creates the translated domain, maps doorbell pages and firmware ranges, and
// connects hardware IDs. On failure after domain creation, discards the domain
// before returning.
static oserr_t
__CreateAndConnectDomain(
    _In_    DMAManager_t*            manager,
    _InOut_ DMADomainRegistration_t* registration)
{
    __DomainCreateWork_t*       work = &registration->Work;
    uint64_t                    domainID = registration->ID;
    DMATranslatedDomainConfig_t config;
    oserr_t                     status;

    config = (DMATranslatedDomainConfig_t) {
        .ID = domainID,
        .Host = work->Parameters.Host,
        .RequesterGroup = work->Layout.RequesterGroup,
        .CachePolicy = work->CachePolicy,
        .AddressLimit = work->Layout.AddressLimit,
        .HardwareIDs = &work->HardwareIDs[0],
        .HardwareIDCount = work->HardwareIDCount,
        .Devices = &work->Parameters.Devices[0],
        .DeviceCount = work->Parameters.DeviceCount,
        .AddressSpace = {
            .Bounds = work->Layout.Bounds,
            .Granularity = DMA_DOMAIN_GRANULE,
            .Reserved = &work->Layout.Reserved[0],
            .ReservedCount = work->Layout.ReservedCount
        }
    };

    status = DMATranslatedDomainCreate(manager, registration->Unit, &config, &registration->Domain);
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareDomain: DMATranslatedDomainCreate domain %llu failed: %u",
              (unsigned long long)domainID, status);
        return status;
    }

    status = DMATranslatedDomainMapDoorbells(
        registration->Domain,
        &work->DoorbellPages[0],
        work->DoorbellPageCount
    );
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareDomain: DMATranslatedDomainMapDoorbells domain %llu, %u pages failed: %u",
              (unsigned long long)domainID, work->DoorbellPageCount, status);
        __DiscardCreatedDomain(&registration->Domain, domainID, status);
        return status;
    }

    status = DMATranslatedDomainMapFirmwareMemory(
        registration->Domain,
        &work->FirmwareRanges[0],
        work->FirmwareRangeCount
    );
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareDomain: DMATranslatedDomainMapFirmwareMemory domain %llu, %u ranges failed: %u",
              (unsigned long long)domainID, work->FirmwareRangeCount, status);
        __DiscardCreatedDomain(&registration->Domain, domainID, status);
        return status;
    }

    status = DMATranslatedDomainConnect(registration->Domain);
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareDomain: DMATranslatedDomainConnect domain %llu failed: %u",
              (unsigned long long)domainID, status);
        __DiscardCreatedDomain(&registration->Domain, domainID, status);
        return status;
    }

    return OS_EOK;
}

oserr_t
DMAManagerPrepareDomain(
    _In_  DMAManager_t*                  manager,
    _In_  const OSDmaDomainParameters_t* parameters,
    _Out_ DMADomainRegistration_t**      registrationOut,
    _Out_ OSDmaDomainId_t*               domainOut)
{
    DMADomainRegistration_t* registration;
    oserr_t                  status;

    if (manager == NULL || parameters == NULL ||
        registrationOut == NULL || domainOut == NULL) {
        ERROR("DMAManagerPrepareDomain: missing manager %p, parameters %p or output",
              (void*)manager, (const void*)parameters);
        return OS_EINVALPARAMS;
    }

    // 1. Allocate working memory, copy and check the request (windows included),
    //    and take a domain ID (the requester group is derived from the ID).
    // 2. Wait for the boot-time start of the IOMMU units.
    // 3. Resolve every requester to a unit and hardware ID, then query doorbell
    //    pages and firmware reserved memory ranges.
    // 4. Build the domain address layout keeping PCI windows, unit ranges, and
    //    firmware memory out of the allocator, then create the domain.
    // 5. Map doorbell pages and firmware memory one to one.
    // 6. Connect hardware IDs so the unit translates for the domain.
    // The domain stays marked busy until DMAManagerPublishDomain or
    // DMAManagerCancelDomain runs.
    registration = kmalloc(sizeof(DMADomainRegistration_t));
    if (registration == NULL) {
        ERROR("DMAManagerPrepareDomain: allocating %u bytes for manager %u failed",
              (unsigned int)sizeof(DMADomainRegistration_t), manager->ID);
        return OS_EOOM;
    }
    memset(registration, 0, sizeof(DMADomainRegistration_t));
    registration->ManagerID = manager->ID;
    registration->Work.Parameters = *parameters;

    status = __ValidateAndResolveDomain(manager, registration);
    if (status != OS_EOK) {
        kfree(registration);
        return status;
    }

    status = __CreateAndConnectDomain(manager, registration);
    if (status != OS_EOK) {
        kfree(registration);
        return status;
    }

    *domainOut = (OSDmaDomainId_t) { .Value = registration->ID };
    *registrationOut = registration;
    return OS_EOK;
}

oserr_t
DMAManagerPublishDomain(
    _InOut_ DMADomainRegistration_t** registration)
{
    DMADomainRegistration_t* prepared;
    oserr_t                  status;

    if (registration == NULL || *registration == NULL) {
        ERROR("DMAManagerPublishDomain: missing registration");
        return OS_EINVALPARAMS;
    }

    prepared = *registration;
    *registration = NULL;

    status = DMATranslatedDomainEndCall(prepared->Domain);
    if (status != OS_EOK) {
        ERROR("DMAManagerPublishDomain: DMATranslatedDomainEndCall domain %llu failed: %u",
              (unsigned long long)prepared->ID, status);
        kfree(prepared);
        return status;
    }

    __LogCreatedDomain(&prepared->Work, prepared->ID, prepared->ManagerID, prepared->Unit);
    kfree(prepared);
    return OS_EOK;
}

void
DMAManagerCancelDomain(
    _InOut_Opt_ DMADomainRegistration_t** registration)
{
    DMADomainRegistration_t* prepared;

    if (registration == NULL || *registration == NULL) {
        return;
    }

    prepared = *registration;
    *registration = NULL;

    if (prepared->Domain != NULL) {
        __DiscardCreatedDomain(&prepared->Domain, prepared->ID, OS_ECANCELLED);
    }
    kfree(prepared);
}

oserr_t
DMAManagerDestroyDomain(
    _In_ DMAManager_t* manager,
    _In_ uint64_t      domainID)
{
    DMATranslatedDomain_t* domain = NULL;
    oserr_t                status;
    oserr_t                endStatus;

    if (manager == NULL || domainID == 0) {
        ERROR("DMAManagerDestroyDomain: invalid manager %p or domain ID %llu",
              (void*)manager, (unsigned long long)domainID);
        return OS_EINVALPARAMS;
    }

    status = DMATranslatedDomainBeginCall(manager, domainID, &domain);
    if (status != OS_EOK) {
        ERROR("DMAManagerDestroyDomain: DMATranslatedDomainBeginCall domain %llu failed: %u",
              (unsigned long long)domainID, status);
        return status;
    }

    // A successful destroy frees the domain, so the call only ends when the
    // domain is still there. The caller may then try again with the same ID.
    status = DMATranslatedDomainDestroy(&domain);
    if (status != OS_EOK) {
        ERROR("DMAManagerDestroyDomain: DMATranslatedDomainDestroy domain %llu failed: %u",
              (unsigned long long)domainID, status);
        endStatus = DMATranslatedDomainEndCall(domain);
        if (endStatus != OS_EOK) {
            ERROR("DMAManagerDestroyDomain: DMATranslatedDomainEndCall domain %llu failed: %u",
                  (unsigned long long)domainID, endStatus);
        }
    }
    return status;
}
