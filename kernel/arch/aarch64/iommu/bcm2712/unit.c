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
 * Broadcom BCM2712 IOMMU probing, startup and teardown.
 */

#include <debug.h>
#include <heap.h>
#include <log.h>
#include <string.h>

#include "private.h"
#include <arm64/memory.h>

static const DMAIOMMUBackendOps_t g_operations = {
    .CreateSpace = BCM2712SpaceCreate,
    .DestroySpace = BCM2712SpaceDestroy,
    .PrepareMapping = BCM2712MappingPrepare,
    .InstallMapping = BCM2712MappingInstall,
    .RemoveMapping = BCM2712MappingRemove,
    .DestroyMapping = BCM2712MappingDestroy,
    .PrepareHardwareIDs = BCM2712HardwareIDsPrepare,
    .ConnectHardwareIDs = BCM2712HardwareIDsConnect,
    .DisconnectHardwareIDs = BCM2712HardwareIDsDisconnect,
    .DestroyHardwareIDs = BCM2712HardwareIDsDestroy
};

static bool
__IsSupportedDescription(
    _In_ const BCM2712IommuDescription_t* description)
{
    if (description->RegisterBase == 0 || description->RegisterLength < BCM2712_IOMMU_WINDOW_MIN ||
        (description->RegisterBase & 3ULL) != 0 ||
        description->RegisterBase > UINT64_MAX - (description->RegisterLength - 1ULL)) {
        return false;
    }

    if (description->SiblingCount > BCM2712_IOMMU_MAX_SIBLINGS) {
        return false;
    }

    if ((description->IovaOffset & (BCM2712_IOMMU_IOVA_OFFSET_ALIGN - 1ULL)) != 0 ||
        description->IovaOffset > UINT64_MAX - BCM2712_IOMMU_ADDRESS_LIMIT) {
        return false;
    }
    return true;
}

static oserr_t
__CheckSiblingsIdle(
    _In_ const BCM2712IommuUnit_t* unit)
{
    for (uint32_t i = 0; i < unit->Description.SiblingCount; i++) {
        const BCM2712IommuSibling_t* sibling = &unit->Description.Siblings[i];
        uintptr_t                    regs;
        uint32_t                     ctrl;

        if (sibling->RegisterLength < BCM2712_IOMMU_WINDOW_MIN) {
            ERROR("__CheckSiblingsIdle: sibling 0x%llx window 0x%llx is too small",
                  (unsigned long long)sibling->RegisterBase,
                  (unsigned long long)sibling->RegisterLength);
            return OS_ENOTSUPPORTED;
        }

        regs = Arm64MapDevice(sibling->RegisterBase, sibling->RegisterLength);
        if (regs == 0) {
            ERROR("__CheckSiblingsIdle: mapping sibling 0x%llx failed",
                  (unsigned long long)sibling->RegisterBase);
            return OS_EOOM;
        }

        ctrl = __BCM2712Read32(regs, BCM2712_REG_CTRL);
        if (ctrl == UINT32_MAX) {
            WARNING("__CheckSiblingsIdle: sibling 0x%llx CTRL reads all ones, refusing unit 0x%llx",
                    (unsigned long long)sibling->RegisterBase,
                    (unsigned long long)unit->Description.RegisterBase);
            return OS_ENOTSUPPORTED;
        }

        if ((ctrl & BCM2712_CTRL_ENABLE) != 0) {
            WARNING("__CheckSiblingsIdle: sibling 0x%llx is translating (CTRL=0x%x), refusing unit 0x%llx",
                    (unsigned long long)sibling->RegisterBase, ctrl,
                    (unsigned long long)unit->Description.RegisterBase);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

static oserr_t
__StartLocked(
    _In_ void* context)
{
    BCM2712IommuUnit_t* unit = context;
    uint32_t            ctrl;
    uint32_t            ptBase;
    uint32_t            addrCap;
    uint32_t            bypassStart;
    uint32_t            bypassEnd;
    uint32_t            misc;
    uint32_t            illegalAdr;
    uint32_t            vioAddr;
    uint32_t            debugInfo;
    uint32_t            cacheCtrl = 0;
    uint32_t            version;
    uint32_t            vaWidth;
    uint32_t            paWidth;
    uint32_t            paBits;
    oserr_t             status;

    status = DMAIOMMUUnitCheck(unit->Base.Backend);
    if (status != OS_EOK) {
        return status;
    }

    // Start only reads hardware state and allocates kernel control memory.
    // Register writes happen at ConnectHardwareIDs.
    ctrl = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_CTRL);
    ptBase = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_PT_PA_BASE);
    addrCap = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_ADDR_CAP);
    bypassStart = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_BYPASS_START);
    bypassEnd = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_BYPASS_END);
    misc = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_MISC);
    illegalAdr = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_ILLEGAL_ADR);
    vioAddr = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_VIO_ADDR);
    debugInfo = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_DEBUG_INFO);

    if (debugInfo == 0 || debugInfo == UINT32_MAX || ctrl == UINT32_MAX) {
        unit->FoundState = BCM2712IommuFoundUnreadable;
        unit->HardwareState = BCM2712IommuUnitRefused;
        WARNING("BCM2712 IOMMU at 0x%llx is unreadable (CTRL=0x%x DEBUG_INFO=0x%x)",
                (unsigned long long)unit->Description.RegisterBase, ctrl, debugInfo);
        return OS_ENOTSUPPORTED;
    }

    version = BCM2712_DEBUG_VERSION(debugInfo);
    vaWidth = BCM2712_DEBUG_VA_WIDTH(debugInfo);
    paWidth = BCM2712_DEBUG_PA_WIDTH(debugInfo);
    if (version < BCM2712_DEBUG_MIN_VERSION ||
        vaWidth < BCM2712_DEBUG_MIN_WIDTH ||
        paWidth < BCM2712_DEBUG_MIN_WIDTH ||
        (debugInfo & BCM2712_DEBUG_BYPASS) == 0) {
        unit->FoundState = (ctrl & BCM2712_CTRL_ENABLE) != 0 ?
                           BCM2712IommuFoundTranslating : BCM2712IommuFoundOff;
        unit->HardwareState = BCM2712IommuUnitRefused;
        WARNING("BCM2712 IOMMU at 0x%llx unsupported DEBUG_INFO=0x%x (ver=%u va=%u pa=%u)",
                (unsigned long long)unit->Description.RegisterBase, debugInfo,
                version, vaWidth, paWidth);
        return OS_ENOTSUPPORTED;
    }

    unit->FoundState = (ctrl & BCM2712_CTRL_ENABLE) != 0 ?
                       BCM2712IommuFoundTranslating : BCM2712IommuFoundOff;

    if (unit->Description.Cache != NULL) {
        status = BCM2712IommuCacheReadCtrl(unit->Description.Cache, &cacheCtrl);
        if (status != OS_EOK) {
            unit->HardwareState = BCM2712IommuUnitRefused;
            WARNING("BCM2712 IOMMU at 0x%llx cache unit at 0x%llx unreadable (%u)",
                    (unsigned long long)unit->Description.RegisterBase,
                    (unsigned long long)unit->Description.Cache->RegisterBase, status);
            return OS_ENOTSUPPORTED;
        }

        status = __CheckSiblingsIdle(unit);
        if (status != OS_EOK) {
            unit->HardwareState = BCM2712IommuUnitRefused;
            return status;
        }
    }

    paBits = BCM2712_DEBUG_PA_BIAS + paWidth;
    if (paBits > BCM2712_MAX_PA_BITS) {
        paBits = BCM2712_MAX_PA_BITS;
    }
    unit->PhysicalLimit = (1ULL << paBits) - 1ULL;

    DEBUG("BCM2712 IOMMU 0x%llx found=%u CTRL=0x%x PT=0x%x CAP=0x%x BYP=0x%x..0x%x MISC=0x%x ILL=0x%x VIO=0x%x DBG=0x%x CACHE=0x%x",
           (unsigned long long)unit->Description.RegisterBase, (uint32_t)unit->FoundState,
           ctrl, ptBase, addrCap, bypassStart, bypassEnd, misc, illegalAdr, vioAddr, debugInfo, cacheCtrl);

    if ((ctrl & BCM2712_CTRL_STICKY_FAULTS) != 0) {
        WARNING("BCM2712 IOMMU 0x%llx started with sticky fault flags 0x%x (VIO_ADDR=0x%x)",
                (unsigned long long)unit->Description.RegisterBase,
                ctrl & BCM2712_CTRL_STICKY_FAULTS, vioAddr);
    }

    status = DMAIOMMUMemoryInitialize(
        &unit->Base.Memory,
        (size_t)BCM2712_IOMMU_POOL_PAGES * DMA_IOMMU_MEMORY_PAGE_SIZE,
        unit->PhysicalLimit
    );
    if (status != OS_EOK) {
        ERROR("BCM2712 IOMMU 0x%llx table pool allocation failed: %u",
              (unsigned long long)unit->Description.RegisterBase, status);
        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {
            DMAIOMMUUnitBaseFail(&unit->Base, status);
        }
        unit->HardwareState = BCM2712IommuUnitRefused;
        return status;
    }

    // Table writes rely on uncached table memory plus cache flush and barrier.
    // Refuse to start if the device memory pool is CPU cached.
    if (unit->Base.Memory.Allocation.Cached) {
        oserr_t destroyStatus;

        ERROR("BCM2712 IOMMU 0x%llx refuses cached device pool",
              (unsigned long long)unit->Description.RegisterBase);
        destroyStatus = DMAIOMMUMemoryDestroy(&unit->Base.Memory);
        if (destroyStatus != OS_EOK) {
            ERROR("BCM2712 IOMMU 0x%llx pool cleanup after cache refusal failed: %u",
                  (unsigned long long)unit->Description.RegisterBase, destroyStatus);
            DMAIOMMUUnitBaseFail(&unit->Base, destroyStatus);
        }
        unit->HardwareState = BCM2712IommuUnitRefused;
        return OS_ENOTSUPPORTED;
    }

    status = DMAIOMMUMemoryAllocate(&unit->Base.Memory, DMA_IOMMU_MEMORY_PAGE_SIZE,
                                    DMA_IOMMU_MEMORY_PAGE_SIZE, &unit->DefaultPage);
    if (status != OS_EOK) {
        ERROR("BCM2712 IOMMU 0x%llx default page allocation failed: %u",
              (unsigned long long)unit->Description.RegisterBase, status);
        goto cleanupPool;
    }

    status = DMAIOMMUMemoryAllocate(&unit->Base.Memory, DMA_IOMMU_MEMORY_PAGE_SIZE,
                                    DMA_IOMMU_MEMORY_PAGE_SIZE, &unit->BlockingTable);
    if (status != OS_EOK) {
        oserr_t freeStatus;

        ERROR("BCM2712 IOMMU 0x%llx blocking table allocation failed: %u",
              (unsigned long long)unit->Description.RegisterBase, status);
        freeStatus = DMAIOMMUMemoryFree(&unit->Base.Memory, &unit->DefaultPage);
        if (freeStatus != OS_EOK) {
            DMAIOMMUUnitBaseFail(&unit->Base, freeStatus);
        }
        goto cleanupPool;
    }

    BCM2712TableConfigInitialize(unit, debugInfo);
    unit->HardwareState = BCM2712IommuUnitRead;
    return OS_EOK;

cleanupPool:
    if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {
        DMAIOMMUUnitBaseFail(&unit->Base, status);
    } else {
        oserr_t destroyStatus = DMAIOMMUMemoryDestroy(&unit->Base.Memory);
        if (destroyStatus != OS_EOK) {
            DMAIOMMUUnitBaseFail(&unit->Base, destroyStatus);
        }
    }
    unit->HardwareState = BCM2712IommuUnitRefused;
    return status;
}

static oserr_t
__ShutdownLocked(
    _In_ void* context)
{
    BCM2712IommuUnit_t* unit = context;
    oserr_t             status;

    if (unit->DefaultPage.Length != 0) {
        status = DMAIOMMUMemoryFree(&unit->Base.Memory, &unit->DefaultPage);
        if (status != OS_EOK) {
            DMAIOMMUUnitBaseFail(&unit->Base, status);
            return status;
        }
    }

    if (unit->BlockingTable.Length != 0) {
        status = DMAIOMMUMemoryFree(&unit->Base.Memory, &unit->BlockingTable);
        if (status != OS_EOK) {
            DMAIOMMUUnitBaseFail(&unit->Base, status);
            return status;
        }
    }

    return DMAIOMMUMemoryDestroy(&unit->Base.Memory);
}

static oserr_t
__PollLocked(
    _In_  void*            context,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    return BCM2712FaultPoll(context, faults, capacity, countOut);
}

oserr_t
BCM2712RecordTimeout(
    _In_ BCM2712IommuUnit_t* unit)
{
    unit->ConsecutiveTimeouts++;
    if (unit->ConsecutiveTimeouts >= 2U) {
        ERROR("BCM2712RecordTimeout: unit 0x%llx timed out twice in a row, failing unit",
              (unsigned long long)unit->Description.RegisterBase);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_ETIMEOUT);
        return OS_ECANCELLED;
    }
    return OS_ETIMEOUT;
}

void
BCM2712ResetTimeouts(
    _In_ BCM2712IommuUnit_t* unit)
{
    unit->ConsecutiveTimeouts = 0;
}

oserr_t
BCM2712IommuUnitCreate(
    _In_    const BCM2712IommuDescription_t* description,
    _InOut_ BCM2712IommuUnit_t**             unitOut)
{
    BCM2712IommuUnit_t*  unit;
    DMAIOMMUUnitConfig_t config;
    oserr_t              status;

    if (description == NULL || unitOut == NULL) {
        return OS_EINVALPARAMS;
    }

    if (*unitOut != NULL) {
        return OS_EBUSY;
    }

    if (!__IsSupportedDescription(description)) {
        ERROR("BCM2712IommuUnitCreate: unsupported description base 0x%llx length 0x%llx",
              (unsigned long long)description->RegisterBase,
              (unsigned long long)description->RegisterLength);
        return OS_ENOTSUPPORTED;
    }

    unit = kmalloc(sizeof(BCM2712IommuUnit_t));
    if (unit == NULL) {
        return OS_EOOM;
    }

    memset(unit, 0, sizeof(BCM2712IommuUnit_t));
    unit->Description = *description;

    status = DMAIOMMUUnitBaseInitialize(
        &unit->Base,
        description->RegisterBase,
        description->RegisterLength,
        Arm64MapDevice
    );
    if (status != OS_EOK) {
        kfree(unit);
        return status;
    }

    // The unit translates the 4 GiB window [IovaOffset, IovaOffset + 4 GiB)
    // with no bypass range. Hardware sees addresses with IovaOffset subtracted
    // by inbound bus translation, so the page table itself remains 32-bit.
    config = (DMAIOMMUUnitConfig_t) {
        .Granularity = DMA_IOMMU_MEMORY_PAGE_SIZE,
        .AddressLimit = description->IovaOffset + BCM2712_IOMMU_ADDRESS_LIMIT,
        .PhysicalLimit = (1ULL << BCM2712_MAX_PA_BITS) - 1ULL,
        .CompletionTimeoutNs = DMA_IOMMU_WAIT_MAX_NS
    };

    status = DMAIOMMUUnitCreate(&config, &g_operations, unit, &unit->Base.Backend);
    if (status != OS_EOK) {
        ERROR("BCM2712IommuUnitCreate: generic unit creation at 0x%llx failed: %u",
              (unsigned long long)description->RegisterBase, status);
        kfree(unit);
        return status;
    }

    *unitOut = unit;
    return OS_EOK;
}

oserr_t
BCM2712IommuUnitStart(
    _In_ BCM2712IommuUnit_t* unit)
{
    if (unit == NULL) {
        return OS_EINVALPARAMS;
    }
    return DMAIOMMUUnitBaseStart(&unit->Base, __StartLocked, unit);
}

oserr_t
BCM2712IommuUnitPoll(
    _In_  BCM2712IommuUnit_t* unit,
    _Out_ DMAIOMMUFault_t*    faults,
    _In_  uint32_t            capacity,
    _Out_ uint32_t*           countOut)
{
    if (unit == NULL) {
        if (countOut != NULL) {
            *countOut = 0;
        }
        return OS_EINVALPARAMS;
    }
    return DMAIOMMUUnitBasePoll(&unit->Base, __PollLocked, unit, faults, capacity, countOut);
}

DMAIOMMUUnit_t*
BCM2712IommuUnitGetBackend(
    _In_ BCM2712IommuUnit_t* unit)
{
    return unit == NULL ? NULL : unit->Base.Backend;
}

oserr_t
BCM2712IommuUnitDestroy(
    _InOut_ BCM2712IommuUnit_t** unit)
{
    BCM2712IommuUnit_t* unitToDestroy;
    oserr_t             status;

    if (unit == NULL || *unit == NULL) {
        return OS_EOK;
    }

    unitToDestroy = *unit;
    status = DMAIOMMUUnitBaseDestroy(&unitToDestroy->Base, __ShutdownLocked, unitToDestroy);
    if (status != OS_EOK) {
        return status;
    }

    kfree(unitToDestroy);
    *unit = NULL;
    return OS_EOK;
}
