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
 * Boot-time IOMMU hooks for x86 (dma/iommu.h). With VALI_X86_IOMMU, discovery
 * decodes the ACPI DMAR table, creates the Intel VT-d units that may be started
 * and adds them to the shared boot unit list (iommu/units.c). The shared list
 * starts them and polls them for faults (memory/dma/iommu/boot-units.c). A PCI
 * function behind a started unit has a route. AMD units are not supported.
 *
 * The build sets VALI_X86_IOMMU for AMD64 when the CMake option of the same
 * name is on (kernel/arch/x86/CMakeLists.txt). i386 builds never have it.
 * Without it x86 adds no unit, no PCI function has a route and every ACPI
 * device uses direct DMA. VALI_X86_IOMMU_RESERVED_MEMORY changes which units
 * discovery starts and is only used in iommu/units.c.
 */

#include <debug.h>
#include <dma/iommu.h>
#include <os/types/acpi_pci.h>
#include <string.h>

#if defined(VALI_X86_IOMMU)
#include <arch/iommu.h>
#include <x86/iommu-units.h>
#endif

void
ArchIommuDiscover(void)
{
#if defined(VALI_X86_IOMMU)
    oserr_t status;

    // OS_ENOENT means that firmware describes no unit. For any other failure
    // the DMAR decoder has logged the error, and this line says what follows
    // from it. The boot continues.
    status = X86IommuUnitsDiscover();
    if (status != OS_EOK && status != OS_ENOENT) {
        WARNING("ArchIommuDiscover: no IOMMU unit will be started, every PCI segment keeps direct DMA: %u",
                status);
    }
#else
    TRACE("ArchIommuDiscover: no IOMMU unit is started in this build");
#endif
}

oserr_t
ArchIommuResolvePci(
    _In_  const OSDmaRequester_t* requester,
    _Out_ DMAIOMMURoute_t*        routeOut)
{
    if (requester == NULL || routeOut == NULL) {
        ERROR("ArchIommuResolvePci: missing requester or route output");
        return OS_EINVALPARAMS;
    }

#if defined(VALI_X86_IOMMU)
    return X86IommuUnitsResolvePci(requester, routeOut);
#else
    TRACE("ArchIommuResolvePci: %u:%04x has no IOMMU support in this build", requester->Segment, requester->Id);
    return OS_ENOTSUPPORTED;
#endif
}

oserr_t
ArchIommuResolveAcpiDevice(
    _In_  const char*           path,
    _Out_ OSFirmwareDmaRoute_t* routeOut)
{
    if (path == NULL || routeOut == NULL) {
        ERROR("ArchIommuResolveAcpiDevice: missing path or route output");
        return OS_EINVALPARAMS;
    }

    memset(routeOut, 0, sizeof(OSFirmwareDmaRoute_t));

#if defined(VALI_X86_IOMMU)
    // Discovery has logged why the devices get no route, so this is not logged
    // for every device again.
    if (X86IommuUnitsCheckNamespaceDevices() != OS_EOK) {
        TRACE("ArchIommuResolveAcpiDevice: %s: no DMA route", path);
        routeOut->Status = OS_ENOTSUPPORTED;
        return OS_EOK;
    }
#endif

    // No unit that the kernel starts serves an ACPI namespace device, so every
    // device uses physical addresses. x86 keeps device DMA coherent with the
    // CPU caches.
    routeOut->Status = OS_EOK;
    routeOut->Flags = ACPI_PCI_DMA_DIRECT;
    routeOut->TableCoherent = 1;
    routeOut->AddressLimit = UINT64_MAX;
    return OS_EOK;
}

oserr_t
ArchIommuResolveDeviceTree(
    _In_  uint32_t         phandle,
    _Out_ DMAIOMMURoute_t* routeOut)
{
    if (routeOut == NULL) {
        return OS_EINVALPARAMS;
    }

    (void)phandle;
    TRACE("ArchIommuResolveDeviceTree: phandle 0x%x has no IOMMU support on x86", phandle);
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchIommuResolveAcpiDomain(
    _In_  const char*                path,
    _Out_ DMAIOMMUUnit_t**           unitOut,
    _Out_ uint32_t*                  hardwareIDs,
    _In_  uint32_t                   capacity,
    _Out_ uint32_t*                  countOut,
    _Out_ enum SHMDeviceCachePolicy* cachePolicyOut,
    _Out_ uint64_t*                  addressLimitOut)
{
    if (path == NULL || unitOut == NULL || hardwareIDs == NULL || capacity == 0 ||
        countOut == NULL || cachePolicyOut == NULL || addressLimitOut == NULL) {
        return OS_EINVALPARAMS;
    }

    TRACE("ArchIommuResolveAcpiDomain: %s has no translated ACPI domain support on x86", path);
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchIommuGetReservedMemory(
    _In_  const OSDmaRequester_t*  requester,
    _Out_ DMAIOMMUReservedRange_t* ranges,
    _In_  uint32_t                 capacity,
    _Out_ uint32_t*                countOut)
{
    if (requester == NULL || ranges == NULL || countOut == NULL) {
        ERROR("ArchIommuGetReservedMemory: missing requester, ranges or count output");
        return OS_EINVALPARAMS;
    }

#if defined(VALI_X86_IOMMU)
    return X86IommuUnitsGetReservedMemory(requester, ranges, capacity, countOut);
#else
    // This build starts no unit, so no device needs its memory mapped.
    (void)capacity;
    *countOut = 0;
    return OS_EOK;
#endif
}
