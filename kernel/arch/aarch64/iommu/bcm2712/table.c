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
 * Broadcom BCM2712 IOMMU spaces, 32-bit two-level page tables, mappings and
 * hardware ID connection lifecycle.
 */

#include <debug.h>
#include <heap.h>
#include <string.h>

#include "private.h"

static uint64_t
__EncodeTable(
    _In_ uint64_t     tableAddress,
    _In_ unsigned int level)
{
    (void)level;
    return BCM2712_PTE_VALID | ((tableAddress >> DMA_IOMMU_PAGE_SHIFT) & BCM2712_PTE_PPN_MASK);
}

static uint64_t
__EncodeLeafSized(
    _In_ uint64_t               pageAddress,
    _In_ uint64_t               pageSize,
    _In_ enum DMADirection      direction,
    _In_ enum DMAIOMMUPageKind  kind)
{
    uint32_t entry = BCM2712_PTE_VALID;

    (void)kind;
    if (pageSize == BCM2712_PAGE_SIZE_4M) {
        entry |= BCM2712_PTE_SIZE_HUGE;
    } else if (pageSize == BCM2712_PAGE_SIZE_1M) {
        entry |= BCM2712_PTE_SIZE_SUPER;
    } else if (pageSize == BCM2712_PAGE_SIZE_64K) {
        entry |= BCM2712_PTE_SIZE_BIG;
    } else {
        entry |= BCM2712_PTE_SIZE_4K;
    }

    if (direction == DMABidirectional) {
        entry |= BCM2712_PTE_WRITE;
    }

    entry |= (uint32_t)((pageAddress >> DMA_IOMMU_PAGE_SHIFT) & BCM2712_PTE_PPN_MASK);
    return (uint64_t)entry;
}

static uint64_t
__EncodeLeaf(
    _In_ uint64_t               pageAddress,
    _In_ enum DMADirection      direction,
    _In_ enum DMAIOMMUPageKind  kind)
{
    return __EncodeLeafSized(pageAddress, DMA_IOMMU_PAGE_SIZE, direction, kind);
}

static bool
__IsTable(
    _In_ uint64_t     entry,
    _In_ unsigned int level)
{
    (void)level;
    return (entry & BCM2712_PTE_VALID) != 0 &&
           (entry & BCM2712_PTE_SIZE_MASK) != BCM2712_PTE_SIZE_HUGE;
}

static uint64_t
__GetAddress(
    _In_ uint64_t entry)
{
    return (entry & BCM2712_PTE_PPN_MASK) << DMA_IOMMU_PAGE_SHIFT;
}

void
BCM2712TableConfigInitialize(
    _In_ BCM2712IommuUnit_t* unit,
    _In_ uint32_t            debugInfo)
{
    uint32_t bigShift = BCM2712_DEBUG_BIG_SHIFT(debugInfo);
    uint32_t superShift = BCM2712_DEBUG_SUPER_SHIFT(debugInfo);
    uint32_t leafSizeCount = 0;

    memset(&unit->TableFormat, 0, sizeof(unit->TableFormat));
    unit->TableFormat.Levels = 2U;
    unit->TableFormat.EntrySize = 4U;
    unit->TableFormat.LevelBits = 10U;
    unit->TableFormat.EncodeTable = __EncodeTable;
    unit->TableFormat.EncodeLeaf = __EncodeLeaf;
    unit->TableFormat.IsTable = __IsTable;
    unit->TableFormat.GetAddress = __GetAddress;

    // Install TLB size hints in strictly descending order: 4 MiB (huge),
    // 1 MiB (super), then 64 KiB (big). Hardware versions >= 4 always support
    // the 4 MiB hint (one full 1024-entry L2 table) with no DEBUG_INFO shift
    // field. Every 4 KiB L2 leaf in an aligned 4 MiB contiguous run receives
    // BCM2712_PTE_SIZE_HUGE. IsTable only matches L1 table entries, which
    // never carry SIZE_HUGE. Super and big hints are added when DEBUG_INFO
    // reports the expected shift fields.
    unit->TableFormat.LeafSizes[leafSizeCount++] = BCM2712_PAGE_SIZE_4M;
    if (superShift == BCM2712_EXPECTED_SUPER_SHIFT) {
        unit->TableFormat.LeafSizes[leafSizeCount++] = BCM2712_PAGE_SIZE_1M;
    }
    if (bigShift == BCM2712_EXPECTED_BIG_SHIFT) {
        unit->TableFormat.LeafSizes[leafSizeCount++] = BCM2712_PAGE_SIZE_64K;
    }
    unit->TableFormat.LeafSizeCount = leafSizeCount;
    unit->TableFormat.EncodeLeafSized = __EncodeLeafSized;

    // Table pool comes from uncached device memory, so Flush stays NULL and
    // ordering relies on __BCM2712Barrier plus iommuc/TLB invalidation.
    unit->TableConfig = (DMAIOMMUPageTableConfig_t) {
        .Context = &unit->Base,
        .UnitAddress = unit->Description.RegisterBase,
        .Format = &unit->TableFormat,
        .Memory = &unit->Base.Memory,
        .AddressLimit = BCM2712_IOMMU_ADDRESS_LIMIT,
        .PhysicalLimit = unit->PhysicalLimit,
        .Barrier = __BCM2712Barrier,
        .Fail = DMAIOMMUUnitBasePageTableFail,
        .Flush = NULL
    };
}

static oserr_t
__FlushCacheWithTimeout(
    _In_ BCM2712IommuUnit_t*       unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    if (unit->Description.Cache == NULL) {
        return OS_EOK;
    }

    status = BCM2712IommuCacheFlush(unit->Description.Cache, deadline);
    if (status == OS_ETIMEOUT) {
        return BCM2712RecordTimeout(unit);
    }
    if (status != OS_EOK) {
        return DMAIOMMUUnitBaseFail(&unit->Base, status);
    }

    BCM2712ResetTimeouts(unit);
    return OS_EOK;
}

// Every caller runs after the first connect has turned translation on, so the
// unit must read back with ENABLE set.
static oserr_t
__StartFullTlbClear(
    _In_ BCM2712IommuUnit_t* unit)
{
    oserr_t status;

    status = BCM2712CheckCtrl(unit, true, NULL);
    if (status != OS_EOK) {
        return status;
    }

    __BCM2712Write32(
        unit->Base.Registers,
        BCM2712_REG_CTRL,
        BCM2712_CTRL_OPERATING | BCM2712_CTRL_TLB_CLEAR
    );
    __BCM2712Barrier();
    return OS_EOK;
}

static oserr_t
__PollTlbClear(
    _In_ BCM2712IommuUnit_t*       unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    uint32_t ctrl;
    oserr_t  status;

    for (;;) {
        status = BCM2712CheckCtrl(unit, true, &ctrl);
        if (status != OS_EOK) {
            return status;
        }

        if ((ctrl & BCM2712_CTRL_TLB_CLEARING) == 0) {
            BCM2712ResetTimeouts(unit);
            return OS_EOK;
        }
        if (DMAIOMMUDeadlineExpired(deadline)) {
            return BCM2712RecordTimeout(unit);
        }
    }
}

static oserr_t
__MappingCheck(
    _In_ void* spaceContext)
{
    BCM2712Space_t* space = spaceContext;

    if (space->Unit->HardwareState == BCM2712IommuUnitRead) {
        return DMAIOMMUUnitCheck(space->Unit->Base.Backend);
    }
    return BCM2712CheckCtrl(space->Unit, true, NULL);
}

static bool
__MappingIsWaiting(
    _In_ const void* invalidationContext)
{
    const BCM2712Invalidation_t* invalidation = invalidationContext;

    return invalidation->Phase != BCM2712InvalidationIdle;
}

static oserr_t
__MappingInvalidate(
    _In_ void*                                 spaceContext,
    _In_ void*                                 invalidationContext,
    _In_ enum DMAIOMMUTableMappingInvalidation start,
    _In_ const DMAIOMMUDeadline_t*             deadline)
{
    BCM2712Space_t*        space = spaceContext;
    BCM2712IommuUnit_t*    unit = space->Unit;
    BCM2712Invalidation_t* invalidation = invalidationContext;
    oserr_t                status;

    // Hardware does not walk this table until ConnectHardwareIDs attaches it,
    // which performs a full cache flush and TLB clear.
    if (unit->HardwareState == BCM2712IommuUnitRead || unit->ConnectedSpace != space) {
        invalidation->Phase = BCM2712InvalidationIdle;
        return OS_EOK;
    }

    if (start == DMAIOMMUTableMappingInvalidationNew) {
        uint64_t lastByte = invalidation->DeviceAddress + invalidation->Length - 1ULL;

        invalidation->CurrentPage = (uint32_t)((invalidation->DeviceAddress >> DMA_IOMMU_PAGE_SHIFT) &
                                               ~(uint64_t)(BCM2712_SHOOT_DOWN_ALIGN - 1U));
        invalidation->EndPage = (uint32_t)((lastByte >> DMA_IOMMU_PAGE_SHIFT) &
                                           ~(uint64_t)(BCM2712_SHOOT_DOWN_ALIGN - 1U));
        invalidation->Mode = invalidation->Length >= BCM2712_IOMMU_SHOOT_DOWN_THRESHOLD ?
                             BCM2712InvalidateFull : BCM2712InvalidateRange;
        invalidation->Phase = BCM2712InvalidationCacheFlush;
    }

    for (;;) {
        switch (invalidation->Phase) {
            case BCM2712InvalidationIdle:
                return OS_EOK;

            case BCM2712InvalidationCacheFlush:
                status = __FlushCacheWithTimeout(unit, deadline);
                if (status != OS_EOK) {
                    return status;
                }
                if (invalidation->Mode == BCM2712InvalidateFull) {
                    status = __StartFullTlbClear(unit);
                    if (status != OS_EOK) {
                        return status;
                    }
                    invalidation->Phase = BCM2712InvalidationTlbClearWait;
                } else {
                    invalidation->Phase = BCM2712InvalidationShootDownWrite;
                }
                break;

            case BCM2712InvalidationShootDownWrite:
                status = BCM2712CheckCtrl(unit, true, NULL);
                if (status != OS_EOK) {
                    return status;
                }
                __BCM2712Write32(
                    unit->Base.Registers,
                    BCM2712_REG_SHOOT_DOWN,
                    BCM2712_SHOOT_DOWN_SHOOT | invalidation->CurrentPage
                );
                __BCM2712Barrier();
                invalidation->Phase = BCM2712InvalidationShootDownWait;
                break;

            case BCM2712InvalidationShootDownWait: {
                uint32_t shootDown;

                status = BCM2712CheckCtrl(unit, true, NULL);
                if (status != OS_EOK) {
                    return status;
                }
                shootDown = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_SHOOT_DOWN);
                if ((shootDown & BCM2712_SHOOT_DOWN_SHOOTING) == 0) {
                    BCM2712ResetTimeouts(unit);
                    if (invalidation->CurrentPage < invalidation->EndPage) {
                        invalidation->CurrentPage += BCM2712_SHOOT_DOWN_ALIGN;
                        invalidation->Phase = BCM2712InvalidationShootDownWrite;
                    } else {
                        invalidation->Phase = BCM2712InvalidationIdle;
                        return OS_EOK;
                    }
                    break;
                }
                if (DMAIOMMUDeadlineExpired(deadline)) {
                    return BCM2712RecordTimeout(unit);
                }
                break;
            }

            case BCM2712InvalidationTlbClearWait:
                status = __PollTlbClear(unit, deadline);
                if (status != OS_EOK) {
                    return status;
                }
                invalidation->Phase = BCM2712InvalidationIdle;
                return OS_EOK;
        }
    }
}

static const DMAIOMMUTableMappingOps_t g_mappingOps = {
    .WaitReady = NULL,
    .Check = __MappingCheck,
    .Invalidate = __MappingInvalidate,
    .IsWaiting = __MappingIsWaiting
};

oserr_t
BCM2712SpaceCreate(
    _In_    void*  unitContext,
    _InOut_ void** spaceOut)
{
    BCM2712IommuUnit_t* unit = unitContext;
    BCM2712Space_t*     space;
    oserr_t             status;

    if (!DMAIOMMUUnitBaseIsReady(&unit->Base)) {
        return OS_EBUSY;
    }

    space = kmalloc(sizeof(BCM2712Space_t));
    if (space == NULL) {
        return OS_EOOM;
    }

    memset(space, 0, sizeof(BCM2712Space_t));
    space->Unit = unit;
    ELEMENT_INIT(&space->Link, 0, space);

    status = DMAIOMMUPageTableCreate(&space->Table, &unit->TableConfig);
    if (status != OS_EOK) {
        kfree(space);
        return status;
    }

    if (list_append(&unit->Base.Spaces, &space->Link) != 0) {
        ERROR("BCM2712SpaceCreate: failed to link space at 0x%llx",
              (unsigned long long)unit->Description.RegisterBase);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);
        return OS_EUNKNOWN;
    }

    *spaceOut = space;
    return OS_EOK;
}

void
BCM2712SpaceDestroy(
    _In_ void* unitContext,
    _In_ void* spaceContext)
{
    BCM2712IommuUnit_t* unit = unitContext;
    BCM2712Space_t*     space = spaceContext;
    oserr_t             status;

    if (DMAIOMMUUnitBaseIsUnreliable(&unit->Base) || space->Connection != NULL ||
        space->Table.MappingCount != 0 || unit->ConnectedSpace == space) {
        ERROR("BCM2712SpaceDestroy: space at 0x%llx still active (mappings=%u connection=%p)",
              (unsigned long long)unit->Description.RegisterBase,
              space->Table.MappingCount, (void*)space->Connection);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EBUSY);
        return;
    }

    status = DMAIOMMUPageTableDestroy(&space->Table);
    if (status != OS_EOK) {
        return;
    }

    if (list_remove(&unit->Base.Spaces, &space->Link) != 0) {
        ERROR("BCM2712SpaceDestroy: failed to unlink space at 0x%llx",
              (unsigned long long)unit->Description.RegisterBase);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);
        return;
    }

    kfree(space);
}

oserr_t
BCM2712MappingPrepare(
    _In_    void*                          spaceContext,
    _In_    const DMAIOMMUMappingConfig_t* config,
    _InOut_ void**                         mappingOut)
{
    BCM2712Space_t*   space = spaceContext;
    BCM2712Mapping_t* mapping;
    oserr_t           status;

    if (config == NULL || mappingOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // BCM2712 PTEs have no read-disable bit (valid implies readable), and no
    // device memory attributes. Never widen DMAFromDevice to read+write.
    if (config->Direction == DMAFromDevice) {
        return OS_ENOTSUPPORTED;
    }
    if (config->Kind != DMAIOMMUPageRam) {
        return OS_ENOTSUPPORTED;
    }

    // Reject addresses below the unit's bus dma-iova-offset before subtracting
    // it to obtain the 32-bit table and SHOOT_DOWN address.
    if (config->DeviceAddress < space->Unit->Description.IovaOffset) {
        return OS_EINVALPARAMS;
    }

    mapping = kmalloc(sizeof(BCM2712Mapping_t));
    if (mapping == NULL) {
        return OS_EOOM;
    }

    memset(mapping, 0, sizeof(BCM2712Mapping_t));
    mapping->TranslatedConfig = *config;
    mapping->TranslatedConfig.DeviceAddress -= space->Unit->Description.IovaOffset;
    mapping->Invalidation.DeviceAddress = mapping->TranslatedConfig.DeviceAddress;
    mapping->Invalidation.Length = config->Length;

    status = DMAIOMMUPageTableMappingReserve(&space->Table, &mapping->TranslatedConfig, &mapping->Base.Table);
    if (status != OS_EOK) {
        if (!DMAIOMMUPageTableMappingHoldsPages(&mapping->Base.Table)) {
            kfree(mapping);
        }
        return status;
    }

    *mappingOut = mapping;
    return OS_EOK;
}

oserr_t
BCM2712MappingInstall(
    _In_ void*    spaceContext,
    _In_ void*    mappingContext,
    _In_ uint64_t timeoutNs)
{
    BCM2712Space_t*   space = spaceContext;
    BCM2712Mapping_t* mapping = mappingContext;

    return DMAIOMMUTableMappingInstall(
        &space->Table,
        &mapping->Base,
        &g_mappingOps,
        space,
        &mapping->Invalidation,
        timeoutNs
    );
}

oserr_t
BCM2712MappingRemove(
    _In_ void*    spaceContext,
    _In_ void*    mappingContext,
    _In_ uint64_t timeoutNs)
{
    BCM2712Space_t*   space = spaceContext;
    BCM2712Mapping_t* mapping = mappingContext;

    return DMAIOMMUTableMappingRemove(
        &space->Table,
        &mapping->Base,
        &g_mappingOps,
        space,
        &mapping->Invalidation,
        timeoutNs
    );
}

void
BCM2712MappingDestroy(
    _In_ void* spaceContext,
    _In_ void* mappingContext)
{
    BCM2712Space_t*   space = spaceContext;
    BCM2712Mapping_t* mapping = mappingContext;
    oserr_t           status;

    if (DMAIOMMUUnitBaseIsUnreliable(&space->Unit->Base)) {
        ERROR("BCM2712MappingDestroy: mapping at 0x%llx kept, unit unreliable",
              (unsigned long long)space->Unit->Description.RegisterBase);
        DMAIOMMUUnitBaseFail(&space->Unit->Base, OS_EBUSY);
        return;
    }

    status = DMAIOMMUTableMappingDestroy(&space->Table, &mapping->Base);
    if (status != OS_EOK) {
        return;
    }

    kfree(mapping);
}

oserr_t
BCM2712HardwareIDsPrepare(
    _In_    void*           spaceContext,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _InOut_ void**          connectionOut)
{
    BCM2712Space_t*      space = spaceContext;
    BCM2712IommuUnit_t*  unit = space->Unit;
    BCM2712Connection_t* connection;

    if (hardwareIDs == NULL || connectionOut == NULL) {
        return OS_EINVALPARAMS;
    }

    if (hardwareIDCount != 1U || hardwareIDs[0] != 0) {
        return OS_ENOTSUPPORTED;
    }

    if (*connectionOut != NULL || unit->ActiveConnection != NULL || space->Connection != NULL) {
        return OS_EBUSY;
    }

    connection = kmalloc(sizeof(BCM2712Connection_t));
    if (connection == NULL) {
        return OS_EOOM;
    }

    memset(connection, 0, sizeof(BCM2712Connection_t));
    connection->Phase = BCM2712ConnectionPrepared;
    space->Connection = connection;
    unit->ActiveConnection = connection;
    *connectionOut = connection;
    return OS_EOK;
}

// First write to a unit that Start only read. Sets up the unit for the 4 GiB
// window and turns translation on with the blocking table, which maps
// nothing. Call with the unit mutex held and HardwareState Read.
//
// The unit is off only between the reset write and the enable write at the
// end, and nothing in between can wait or fail. A unit that is off passes
// every device address straight to memory, so the design never lets a call
// return with the unit off (a blocked route never becomes bypass). The shared
// cache is flushed later, after the space's table is in PT_PA_BASE. If that
// flush times out, the unit is still translating.
//
// Translation is turned on without TLB_CLEAR. The connect steps that follow
// flush the shared cache and clear the TLB before the connect succeeds.
static oserr_t
__EnableWithBlockingTable(
    _In_ BCM2712IommuUnit_t* unit)
{
    uint32_t blockingPpn = (uint32_t)(unit->BlockingTable.PhysicalAddress >> DMA_IOMMU_PAGE_SHIFT);
    uint32_t defaultPpn = (uint32_t)(unit->DefaultPage.PhysicalAddress >> DMA_IOMMU_PAGE_SHIFT);
    uint32_t misc;
    oserr_t  status;

    // Save fault flags that were set before this write, so the next Poll
    // reports them. The reset write below clears them in the unit.
    status = BCM2712CheckCtrl(unit, false, NULL);
    if (status != OS_EOK) {
        return status;
    }

    // Reset: translation off, sticky flags and counters cleared. Then
    // two-level mode, the 4 GiB window from address 0 with no bypass range,
    // the blocking table and the default page for refused accesses.
    __BCM2712Write32(unit->Base.Registers, BCM2712_REG_CTRL, BCM2712_CTRL_RESET);
    __BCM2712Barrier();

    misc = __BCM2712Read32(unit->Base.Registers, BCM2712_REG_MISC);
    __BCM2712Write32(
        unit->Base.Registers,
        BCM2712_REG_MISC,
        misc & ~BCM2712_MISC_SINGLE_TABLE
    );
    __BCM2712Barrier();

    __BCM2712Write32(unit->Base.Registers, BCM2712_REG_ADDR_CAP, BCM2712_ADDR_CAP_4G);
    __BCM2712Write32(unit->Base.Registers, BCM2712_REG_BYPASS_START, 0);
    __BCM2712Write32(unit->Base.Registers, BCM2712_REG_BYPASS_END, 0);
    __BCM2712Write32(unit->Base.Registers, BCM2712_REG_PT_PA_BASE, blockingPpn);
    __BCM2712Write32(
        unit->Base.Registers,
        BCM2712_REG_ILLEGAL_ADR,
        BCM2712_ILLEGAL_ADR_ENABLE | defaultPpn
    );
    __BCM2712Barrier();

    __BCM2712Write32(unit->Base.Registers, BCM2712_REG_CTRL, BCM2712_CTRL_OPERATING);
    __BCM2712Barrier();
    unit->HardwareState = BCM2712IommuUnitBlocking;
    return OS_EOK;
}

oserr_t
BCM2712HardwareIDsConnect(
    _In_ void*    spaceContext,
    _In_ void*    connectionContext,
    _In_ uint64_t timeoutNs)
{
    BCM2712Space_t*      space = spaceContext;
    BCM2712IommuUnit_t*  unit = space->Unit;
    BCM2712Connection_t* connection = connectionContext;
    DMAIOMMUDeadline_t   deadline;
    oserr_t              status;

    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    if (connection->Phase == BCM2712ConnectionConnected) {
        return OS_EOK;
    }

    if (connection->Phase == BCM2712ConnectionPrepared) {
        uint32_t rootPpn = (uint32_t)(space->Table.Root.PhysicalAddress >> DMA_IOMMU_PAGE_SHIFT);

        if (unit->HardwareState == BCM2712IommuUnitRead) {
            status = __EnableWithBlockingTable(unit);
            if (status != OS_EOK) {
                return status;
            }
        }

        // From here on translation is on. Every later step only changes which
        // table the unit walks, so no return below can leave the unit off.
        status = BCM2712CheckCtrl(unit, true, NULL);
        if (status != OS_EOK) {
            return status;
        }
        __BCM2712Write32(unit->Base.Registers, BCM2712_REG_PT_PA_BASE, rootPpn);
        __BCM2712Barrier();
        connection->Phase = BCM2712ConnectionCacheFlush;
    }

    if (connection->Phase == BCM2712ConnectionCacheFlush) {
        status = __FlushCacheWithTimeout(unit, &deadline);
        if (status != OS_EOK) {
            return status;
        }

        status = __StartFullTlbClear(unit);
        if (status != OS_EOK) {
            return status;
        }
        connection->Phase = BCM2712ConnectionTlbClearWait;
    }

    if (connection->Phase == BCM2712ConnectionTlbClearWait) {
        status = __PollTlbClear(unit, &deadline);
        if (status != OS_EOK) {
            return status;
        }
        unit->HardwareState = BCM2712IommuUnitTranslating;
        unit->ConnectedSpace = space;
        connection->Phase = BCM2712ConnectionConnected;
    }

    return OS_EOK;
}

oserr_t
BCM2712HardwareIDsDisconnect(
    _In_ void*    spaceContext,
    _In_ void*    connectionContext,
    _In_ uint64_t timeoutNs)
{
    BCM2712Space_t*      space = spaceContext;
    BCM2712IommuUnit_t*  unit = space->Unit;
    BCM2712Connection_t* connection = connectionContext;
    DMAIOMMUDeadline_t   deadline;
    oserr_t              status;

    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    if (connection->Phase == BCM2712ConnectionPrepared ||
        connection->Phase == BCM2712ConnectionDisconnected) {
        connection->Phase = BCM2712ConnectionDisconnected;
        return OS_EOK;
    }

    // A connection past Prepared has gone through the first connect, which
    // turned translation on. So the unit must read back with ENABLE set in
    // every step below, also when the connect itself timed out. Disconnect
    // ends with translation on and the blocking table, the same state a
    // failed or unfinished connect leaves once it is disconnected.
    if (connection->Phase <= BCM2712ConnectionConnected) {
        uint32_t blockingPpn = (uint32_t)(unit->BlockingTable.PhysicalAddress >> DMA_IOMMU_PAGE_SHIFT);

        status = BCM2712CheckCtrl(unit, true, NULL);
        if (status != OS_EOK) {
            return status;
        }

        // Point translation to the zeroed blocking table; never clear CTRL.ENABLE
        // because turning translation off opens bypass for wired hardware blocks.
        __BCM2712Write32(unit->Base.Registers, BCM2712_REG_PT_PA_BASE, blockingPpn);
        __BCM2712Barrier();
        connection->Phase = BCM2712ConnectionDisconnectingCache;
    }

    if (connection->Phase == BCM2712ConnectionDisconnectingCache) {
        status = __FlushCacheWithTimeout(unit, &deadline);
        if (status != OS_EOK) {
            return status;
        }

        status = BCM2712CheckCtrl(unit, true, NULL);
        if (status != OS_EOK) {
            return status;
        }

        __BCM2712Write32(
            unit->Base.Registers,
            BCM2712_REG_CTRL,
            BCM2712_CTRL_OPERATING | BCM2712_CTRL_TLB_CLEAR
        );
        __BCM2712Barrier();
        unit->HardwareState = BCM2712IommuUnitBlocking;
        unit->ConnectedSpace = NULL;
        connection->Phase = BCM2712ConnectionDisconnectingTlb;
    }

    if (connection->Phase == BCM2712ConnectionDisconnectingTlb) {
        status = __PollTlbClear(unit, &deadline);
        if (status != OS_EOK) {
            return status;
        }
        connection->Phase = BCM2712ConnectionDisconnected;
    }

    return OS_EOK;
}

void
BCM2712HardwareIDsDestroy(
    _In_ void* spaceContext,
    _In_ void* connectionContext)
{
    BCM2712Space_t*      space = spaceContext;
    BCM2712IommuUnit_t*  unit = space->Unit;
    BCM2712Connection_t* connection = connectionContext;

    if (!DMAIOMMUUnitBaseIsUnreliable(&unit->Base) &&
        connection->Phase != BCM2712ConnectionPrepared &&
        connection->Phase != BCM2712ConnectionDisconnected) {
        ERROR("BCM2712HardwareIDsDestroy: connection at 0x%llx still active (phase %u)",
              (unsigned long long)unit->Description.RegisterBase, (uint32_t)connection->Phase);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EBUSY);
        return;
    }

    if (space->Connection == connection) {
        space->Connection = NULL;
    }
    if (unit->ActiveConnection == connection) {
        unit->ActiveConnection = NULL;
    }
    kfree(connection);
}
