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
 * Broadcom BCM2712 IOMMU internal state and module interfaces.
 */

#ifndef __BCM2712_IOMMU_PRIVATE_H__
#define __BCM2712_IOMMU_PRIVATE_H__

#include <dma/iommu/deadline.h>
#include <dma/iommu/mapping.h>
#include <dma/iommu/memory.h>
#include <dma/iommu/page-table.h>
#include <dma/iommu/unit-base.h>
#include <ds/list.h>

#include "bcm2712-iommu.h"
#include "registers.h"

// Hardware state observed when Start read registers before any write.
enum BCM2712IommuFoundState {
    BCM2712IommuFoundUnknown = 0,
    BCM2712IommuFoundUnreadable,
    BCM2712IommuFoundOff,
    BCM2712IommuFoundTranslating
};

// Lifecycle of hardware programming under Vali. Once a unit leaves Read,
// translation stays on for good.
enum BCM2712IommuUnitState {
    BCM2712IommuUnitUnread = 0,  // Start has not run yet.
    BCM2712IommuUnitRead,        // Start read the registers. Nothing written.
    BCM2712IommuUnitTranslating, // A space is connected.
    BCM2712IommuUnitBlocking,    // Translation on, and no connect has finished
                                 // since the first connect or the last disconnect.
    BCM2712IommuUnitRefused      // Start refused the unit. Never written.
};

// Range vs full TLB invalidation mode.
enum BCM2712InvalidationMode {
    BCM2712InvalidateRange = 0,
    BCM2712InvalidateFull
};

// Resumable steps of a TLB invalidation.
enum BCM2712InvalidationPhase {
    BCM2712InvalidationIdle = 0,
    BCM2712InvalidationCacheFlush,
    BCM2712InvalidationShootDownWrite,
    BCM2712InvalidationShootDownWait,
    BCM2712InvalidationTlbClearWait
};

// Resumable steps of ConnectHardwareIDs and DisconnectHardwareIDs.
enum BCM2712ConnectionPhase {
    BCM2712ConnectionPrepared = 0,
    BCM2712ConnectionCacheFlush,
    BCM2712ConnectionTlbClearWait,
    BCM2712ConnectionConnected,
    BCM2712ConnectionDisconnectingCache,
    BCM2712ConnectionDisconnectingTlb,
    BCM2712ConnectionDisconnected
};

// Number of sticky fault flags in CTRL (PT_INVALID, WRITE_VIOLATION and
// CAP_EXCEEDED). Each one has a count in FaultLogCounts, see fault.c.
#define BCM2712_FAULT_KIND_COUNT 3U

typedef struct BCM2712Space BCM2712Space_t;

typedef struct BCM2712Invalidation {
    enum BCM2712InvalidationPhase Phase;
    enum BCM2712InvalidationMode  Mode;
    uint64_t                      DeviceAddress;
    uint64_t                      Length;
    uint32_t                      CurrentPage;
    uint32_t                      EndPage;
} BCM2712Invalidation_t;

typedef struct BCM2712Mapping {
    DMAIOMMUTableMapping_t  Base;
    DMAIOMMUMappingConfig_t TranslatedConfig;
    BCM2712Invalidation_t   Invalidation;
} BCM2712Mapping_t;

typedef struct BCM2712Connection {
    enum BCM2712ConnectionPhase Phase;
} BCM2712Connection_t;

struct BCM2712Space {
    element_t            Link;
    BCM2712IommuUnit_t*  Unit;
    DMAIOMMUPageTable_t  Table;
    BCM2712Connection_t* Connection;
};

struct BCM2712IommuUnit {
    DMAIOMMUUnitBase_t          Base;
    BCM2712IommuDescription_t   Description;
    DMAIOMMUPageTableFormat_t   TableFormat;
    DMAIOMMUPageTableConfig_t   TableConfig;
    DMAIOMMUMemoryBlock_t       DefaultPage;
    DMAIOMMUMemoryBlock_t       BlockingTable;
    enum BCM2712IommuFoundState FoundState;
    enum BCM2712IommuUnitState  HardwareState;
    uint64_t                    PhysicalLimit;
    uint32_t                    PendingFaults;
    uint64_t                    FaultLogCounts[BCM2712_FAULT_KIND_COUNT];
    uint32_t                    LastFaultCtrl;
    uint32_t                    LastVioAddr;
    uint32_t                    ConsecutiveTimeouts;
    BCM2712Space_t*             ConnectedSpace;
    BCM2712Connection_t*        ActiveConnection;
};

#ifdef BCM2712_IOMMU_TEST
uint32_t __BCM2712Read32(uintptr_t base, uint32_t offset);
void     __BCM2712Write32(uintptr_t base, uint32_t offset, uint32_t value);
void     __BCM2712Barrier(void);
uint32_t __BCM2712CacheRead32(uintptr_t base, uint32_t offset);
void     __BCM2712CacheWrite32(uintptr_t base, uint32_t offset, uint32_t value);
#else
static inline uint32_t
__BCM2712Read32(
    _In_ uintptr_t base,
    _In_ uint32_t  offset)
{
    return *(volatile uint32_t*)(base + offset);
}

static inline void
__BCM2712Write32(
    _In_ uintptr_t base,
    _In_ uint32_t  offset,
    _In_ uint32_t  value)
{
    *(volatile uint32_t*)(base + offset) = value;
}

static inline void
__BCM2712Barrier(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t
__BCM2712CacheRead32(
    _In_ uintptr_t base,
    _In_ uint32_t  offset)
{
    return *(volatile uint32_t*)(base + offset);
}

static inline void
__BCM2712CacheWrite32(
    _In_ uintptr_t base,
    _In_ uint32_t  offset,
    _In_ uint32_t  value)
{
    *(volatile uint32_t*)(base + offset) = value;
}
#endif

// Timeout accounting in unit.c.
KERNELAPI oserr_t KERNELABI
BCM2712RecordTimeout(
    _In_ BCM2712IommuUnit_t* unit);

KERNELAPI void KERNELABI
BCM2712ResetTimeouts(
    _In_ BCM2712IommuUnit_t* unit);

// Fault latching and polling in fault.c.
KERNELAPI oserr_t KERNELABI
BCM2712CheckCtrl(
    _In_      BCM2712IommuUnit_t* unit,
    _In_      bool                requireEnabled,
    _Out_Opt_ uint32_t*           ctrlOut);

KERNELAPI oserr_t KERNELABI
BCM2712FaultPoll(
    _In_  BCM2712IommuUnit_t* unit,
    _Out_ DMAIOMMUFault_t*    faults,
    _In_  uint32_t            capacity,
    _Out_ uint32_t*           countOut);

// Page-table format setup and backend callbacks in table.c.
KERNELAPI void KERNELABI
BCM2712TableConfigInitialize(
    _In_ BCM2712IommuUnit_t* unit,
    _In_ uint32_t            debugInfo);

KERNELAPI oserr_t KERNELABI
BCM2712SpaceCreate(
    _In_    void*  unitContext,
    _InOut_ void** spaceOut);

KERNELAPI void KERNELABI
BCM2712SpaceDestroy(
    _In_ void* unitContext,
    _In_ void* spaceContext);

KERNELAPI oserr_t KERNELABI
BCM2712MappingPrepare(
    _In_    void*                          spaceContext,
    _In_    const DMAIOMMUMappingConfig_t* config,
    _InOut_ void**                         mappingOut);

KERNELAPI oserr_t KERNELABI
BCM2712MappingInstall(
    _In_ void*    spaceContext,
    _In_ void*    mappingContext,
    _In_ uint64_t timeoutNs);

KERNELAPI oserr_t KERNELABI
BCM2712MappingRemove(
    _In_ void*    spaceContext,
    _In_ void*    mappingContext,
    _In_ uint64_t timeoutNs);

KERNELAPI void KERNELABI
BCM2712MappingDestroy(
    _In_ void* spaceContext,
    _In_ void* mappingContext);

KERNELAPI oserr_t KERNELABI
BCM2712HardwareIDsPrepare(
    _In_    void*           spaceContext,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _InOut_ void**          connectionOut);

KERNELAPI oserr_t KERNELABI
BCM2712HardwareIDsConnect(
    _In_ void*    spaceContext,
    _In_ void*    connectionContext,
    _In_ uint64_t timeoutNs);

KERNELAPI oserr_t KERNELABI
BCM2712HardwareIDsDisconnect(
    _In_ void*    spaceContext,
    _In_ void*    connectionContext,
    _In_ uint64_t timeoutNs);

KERNELAPI void KERNELABI
BCM2712HardwareIDsDestroy(
    _In_ void* spaceContext,
    _In_ void* connectionContext);

#endif //!__BCM2712_IOMMU_PRIVATE_H__
