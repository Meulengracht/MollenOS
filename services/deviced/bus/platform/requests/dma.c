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
 * DMA settings of a platform device. deviced reads them from the device tree
 * to describe the device before its driver loads. The device manager counts the
 * DMA leases of a device, and the device's dependencies stay acquired while it
 * has one (prepare.c).
 */

#include <dma-types.h>
#include <os/syslog.h>
#include <firmware/bindings/dma.h>

#include <bus/platform/records.h>
#include <bus/platform/requests/dma.h>
#include <bus/platform/requests/prepare.h>

// Ranges of one device that PlatformPrepareDma lists in the log. The bundled
// Raspberry Pi 4 tree gives the SD host one range.
#define __DMA_LOG_RANGES 4U

// Collects sibling platform entries on the same bus that share an
// "#iommu-cells = <0>" IOMMU with entry. Every sibling must already carry a
// registry ID and agree on cache policy so one shared domain can serve them.
static oserr_t
__PlatformCollectIommuGroupLocked(
    _In_    struct PlatformEntry* entry,
    _In_    uint32_t              iommuPhandle,
    _InOut_ DmDmaDescription_t*   description)
{
    struct PlatformEntry* other;
    oserr_t               status;

    if (entry->DeviceId == UUID_INVALID || entry->Bus == NULL) {
        TRACE("__PlatformCollectIommuGroupLocked: node %u is not registered yet",
              entry->Firmware.FirmwareNode);
        return OS_EBUSY;
    }

    for (other = entry->Bus->Entries; other != NULL; other = other->Next) {
        uint32_t              otherIommu = 0;
        uint32_t              otherPhandle = 0;
        enum DmDmaCachePolicy otherPolicy = DmDmaCacheUnknown;

        if (other == entry || other->IsBus) {
            continue;
        }

        status = FdtPlatformIommuGroup(entry->Bus->Tree, other->Firmware.FirmwareNode, &otherIommu);
        if (status == OS_ENOENT || (status == OS_EOK && otherIommu != iommuPhandle)) {
            continue;
        }
        if (status != OS_EOK) {
            ERROR("__PlatformCollectIommuGroupLocked: node %u group check failed: %u",
                  other->Firmware.FirmwareNode, status);
            return status;
        }

        if (other->DeviceId == UUID_INVALID) {
            TRACE("__PlatformCollectIommuGroupLocked: sibling node %u is not registered yet",
                  other->Firmware.FirmwareNode);
            return OS_EBUSY;
        }

        status = FdtPlatformTranslatedDma(
            entry->Bus->Tree,
            other->Firmware.FirmwareNode,
            &otherPhandle,
            &otherPolicy
        );
        if (status != OS_EOK) {
            ERROR("__PlatformCollectIommuGroupLocked: sibling node %u translated DMA failed: %u",
                  other->Firmware.FirmwareNode, status);
            return status;
        }

        if (otherPolicy != description->CachePolicy) {
            ERROR("__PlatformCollectIommuGroupLocked: node %u cache policy %u disagrees with %u",
                  other->Firmware.FirmwareNode, otherPolicy, description->CachePolicy);
            return OS_ENOTSUPPORTED;
        }

        status = FdtPlatformAddGroupMember(description, entry->DeviceId, other->DeviceId, otherPhandle);
        if (status != OS_EOK) {
            ERROR("__PlatformCollectIommuGroupLocked: adding sibling node %u to node %u failed: %u",
                  other->Firmware.FirmwareNode, entry->Firmware.FirmwareNode, status);
            return status;
        }
    }
    return OS_EOK;
}

// Caller must hold Bus->Lock on a registered bus that is not being removed.
// Reads static DMA ranges from the device tree without preparing hardware.
static oserr_t
__PlatformDescribeDmaLocked(
    _In_  struct PlatformEntry* entry,
    _Out_ DmDmaDescription_t*   description)
{
    DmDmaDescription_t    result = { 0 };
    uint32_t              phandle = 0;
    uint32_t              iommuPhandle = 0;
    enum DmDmaCachePolicy cachePolicy = DmDmaCacheUnknown;
    oserr_t               status;

    status = FdtPlatformTranslatedDma(
        entry->Bus->Tree,
        entry->Firmware.FirmwareNode,
        &phandle,
        &cachePolicy
    );
    if (status == OS_EOK) {
        // The devices behind an IOMMU may share a stream, so all of them are
        // one recovery group, named by the bus.
        result.HostId = entry->Bus->DeviceId;
        result.RouteKind = DmDmaRouteKindTranslated;
        result.RequesterKind = DmDmaRequesterDeviceTree;
        result.Segment = 0;
        result.RequesterId = phandle;
        result.AddressLimit = UINT64_MAX;
        result.CachePolicy = cachePolicy;

        status = FdtPlatformIommuGroup(entry->Bus->Tree, entry->Firmware.FirmwareNode, &iommuPhandle);
        if (status != OS_EOK && status != OS_ENOENT) {
            ERROR("__PlatformDescribeDmaLocked: node %u FdtPlatformIommuGroup failed: %u",
                  entry->Firmware.FirmwareNode, status);
            return status;
        }
        if (status == OS_EOK && iommuPhandle != 0) {
            status = __PlatformCollectIommuGroupLocked(entry, iommuPhandle, &result);
            if (status != OS_EOK) {
                return status;
            }
        }
        *description = result;
        return OS_EOK;
    }

    if (status != OS_ENOENT) {
        ERROR("__PlatformDescribeDmaLocked: node %u FdtPlatformTranslatedDma failed: %u",
              entry->Firmware.FirmwareNode, status);
        return status;
    }

    status = FdtPlatformDma(entry->Bus->Tree, entry->Firmware.FirmwareNode, &result.Map);
    if (status != OS_EOK) {
        ERROR("__PlatformDescribeDmaLocked: node %u FdtPlatformDma failed: %u",
              entry->Firmware.FirmwareNode, status);
        return status;
    }

    // The device is a recovery group of its own, so when its driver ends with
    // DMA open, no other device of the bus loses its DMA. Devices may share a
    // reset line or a DMA engine without the tree saying so. That is safe here.
    // The bus cannot stop DMA, so the kernel never frees the memory of a group
    // that had to stop. If the bus gets a StopDma, the devices that share such
    // hardware need one common HostId here.
    if (entry->DeviceId == UUID_INVALID) {
        TRACE("__PlatformDescribeDmaLocked: node %u is not registered yet", entry->Firmware.FirmwareNode);
        return OS_EBUSY;
    }
    
    result.HostId = entry->DeviceId;
    result.AddressLimit = UINT64_MAX;
    // Treat the path as non-coherent until we can check cache coherency along
    // every bridge and bus hop, even if the device tree marks this node dma-coherent.
    result.CachePolicy = DmDmaCacheNonCoherent;
    
    *description = result;
    return OS_EOK;
}

oserr_t
PlatformDescribeDma(
    _In_  void*               context,
    _Out_ DmDmaDescription_t* description)
{
    struct PlatformEntry* entry = context;
    oserr_t               status;

    // A bus that is being removed, or not registered yet, answers OS_EBUSY.
    // That is a normal answer, the same as for control requests.
    usched_mtx_lock(&entry->Bus->Lock);
    if (entry->Bus->State == PlatformBusRemoving || entry->Bus->DeviceId == UUID_INVALID) {
        TRACE("PlatformDescribeDma: node %u bus %u is not available (state %u)",
              entry->Firmware.FirmwareNode, entry->Bus->DeviceId, entry->Bus->State);
        usched_mtx_unlock(&entry->Bus->Lock);
        return OS_EBUSY;
    }

    // Device publication queries DMA before a driver loads or calls
    // DevicePrepare, so skip the clock and power checks.
    status = __PlatformDescribeDmaLocked(entry, description);
    if (status != OS_EOK) {
        WARNING("PlatformDescribeDma: node %u description failed: %u",
                entry->Firmware.FirmwareNode, status);
    }
    usched_mtx_unlock(&entry->Bus->Lock);
    return status;
}

// Lists the device address ranges a driver's DMA context gets, once per
// prepared DMA context. The range can differ between board revisions,
// because firmware edits "dma-ranges" (the Raspberry Pi 4 SD host reaches
// only the first 1 GiB of RAM through the 0xc0000000 alias in the bundled
// tree), so bring-up needs it in the log without tracing.
static void
__LogDmaRanges(
    _In_ const struct PlatformEntry*   entry,
    _In_ const struct DmDmaDescription* description)
{
    const DmDmaMap_t* map = &description->Map;
    uint32_t          i;

    if (description->RouteKind == DmDmaRouteKindTranslated) {
        NOTICE("Platform: device %u (node %u) uses translated DMA (phandle %u, %s)",
               entry->DeviceId, entry->Firmware.FirmwareNode, description->RequesterId,
               description->CachePolicy == DmDmaCacheCoherent ? "coherent" : "non-coherent");
        return;
    }

    if (map->Count == 0) {
        NOTICE("Platform: device %u (node %u) has no DMA range", entry->DeviceId, entry->Firmware.FirmwareNode);
        return;
    }
    for (i = 0; i < map->Count && i < __DMA_LOG_RANGES; i++) {
        const FdtDmaRange_t* range = &map->Ranges[i];
        NOTICE("Platform: device %u (node %u) DMA range %u of %u: device 0x%llx-0x%llx is CPU 0x%llx",
               entry->DeviceId, entry->Firmware.FirmwareNode, i + 1, map->Count,
               (unsigned long long)range->DeviceBase,
               (unsigned long long)(range->DeviceBase + range->Length - 1),
               (unsigned long long)range->PhysicalBase);
    }
}

oserr_t
PlatformPrepareDma(
    _In_  void*                    context,
    _In_  uuid_t                   principal,
    _Out_ struct DmDmaDescription* description)
{
    struct PlatformEntry*   entry = context;
    struct PlatformBus*     bus = entry->Bus;
    struct DmDmaDescription result = { 0 };
    oserr_t                 status;

    usched_mtx_lock(&bus->Lock);

    // A request of the device runs and may change its preparation without
    // the bus lock (see the locking rule in dependency/consumer/consumer.h).
    // DmDmaBind calls this with the DMA lock held, so it must not wait for
    // the request. The driver binds again once its request has answered.
    if (DmConsumerIsBusy(&entry->Consumer)) {
        TRACE("PlatformPrepareDma: node %u has a request running (%u)", entry->Firmware.FirmwareNode, OS_EBUSY);
        usched_mtx_unlock(&bus->Lock);
        return OS_EBUSY;
    }

    if (bus->State == PlatformBusRemoving || !DmConsumerIsPrepared(&entry->Consumer) || bus->DeviceId == UUID_INVALID) {
        TRACE("PlatformPrepareDma: node %u bus %u is removing or not ready for DMA",
              entry->Firmware.FirmwareNode, bus->DeviceId);
        usched_mtx_unlock(&bus->Lock);
        return OS_EBUSY;
    }

    // Driver queries pass a process ID (principal), so verify that this process
    // already prepared the device before letting it start DMA. Internal callers
    // can pass UUID_INVALID once they have done their own checks. The device
    // is known to be prepared here, so the answer is OS_EOK or OS_EPERMISSIONS.
    if (principal != UUID_INVALID) {
        status = DmConsumerRequirePreparedBy(&entry->Consumer, principal, "DMA request");
        if (status != OS_EOK) {
            ERROR("PlatformPrepareDma: node %u preparation for principal %u failed (%u)",
                  entry->Firmware.FirmwareNode, principal, status);
            usched_mtx_unlock(&bus->Lock);
            return status;
        }
    }

    status = __PlatformDescribeDmaLocked(entry, &result);
    if (status != OS_EOK) {
        ERROR("PlatformPrepareDma: node %u description failed: %u",
              entry->Firmware.FirmwareNode, status);
        usched_mtx_unlock(&bus->Lock);
        return status;
    }

    __LogDmaRanges(entry, &result);
    *description = result;
    usched_mtx_unlock(&bus->Lock);
    return OS_EOK;
}
