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
 * SMMUv3 internal state and module interfaces.
 *
 * Locking rule:
 * Except for Base.State (which is atomic), every mutable field in these
 * structs is protected by Base.Backend's unit mutex. Generic DMA callbacks
 * enter with that mutex held, and the native unit functions in unit.c acquire
 * it before calling into these modules.
 */

#ifndef __ARM_SMMUV3_PRIVATE_H__
#define __ARM_SMMUV3_PRIVATE_H__

#include <dma/iommu/deadline.h>
#include <dma/iommu/mapping.h>
#include <dma/iommu/memory.h>
#include <dma/iommu/page-table.h>
#include <dma/iommu/unit-base.h>
#include <ds/list.h>
#include <ds/sparse_array.h>
#include <stdatomic.h>

#include <arm64/smmuv3.h>
#include <arm64/stage2-format.h>
#include "registers.h"

// Upper bound on Stream IDs attached in one connection call, keeping stack
// scratch buffers small and duplicate checks fast.
#define SMMUV3_MAX_HARDWARE_IDS 256U

// Upper bound on the Stream ID width the driver uses. Probe takes the width
// the hardware reports in IDR1 and lowers it to this value. Each Level-1 slot
// covers 64 SIDs (SMMUV3_STREAM_SPLIT), so 20 bits give 16384 slots. The
// costs that grow with the width:
// - Level-1 root table: 8 bytes per slot from the unit's control memory pool,
//   aligned to its own size. 128 KiB (32 of the pool's 512 pages) at 20 bits,
//   8 KiB at 16 bits.
// - SMMUv3StreamTable_t records: one per slot in the StreamTables sparse
//   array. The array itself costs 8 bytes per leaf of SMMUV3_STREAM_RECORDS_PER_LEAF
//   records (1 KiB at 20 bits). A leaf of records is only allocated when a
//   device connects with a SID in one of its slots.
// Level-2 pages (4 KiB each) are only allocated for slots a device uses, so
// they do not depend on this bound. 20 bits is what the SMMU of the first
// target machine reports. Its IORT routes use stream ID = (PCI segment << 16)
// + requester ID for eight segments.
#define SMMUV3_MAX_SID_BITS 20U

// Records per leaf of the StreamTables sparse array. 128 records of 32 bytes
// fill one 4 KiB leaf, a single page from kmalloc.
#define SMMUV3_STREAM_RECORDS_PER_LEAF 128U

// Tracks how far SMMUv3UnitStart has progressed through register writes.
// Each "Issued" state means software has written the register, though hardware
// may not have acknowledged it yet. SMMUv3UnitDestroy reads this value so it
// finishes waiting for any pending acknowledgement before changing the register
// again, while leaving untouched any earlier registers that firmware may own.
enum SMMUv3StartProgress {
    SMMUv3NoWrites,
    SMMUv3AbortIssued,
    SMMUv3IrqDisableIssued,
    SMMUv3DisableIssued,
    SMMUv3BasesWritten,
    SMMUv3CommandEnableIssued,
    SMMUv3StartupInvalidation,
    SMMUv3EventEnableIssued,
    SMMUv3TranslationEnableIssued,
    SMMUv3StartupComplete
};

// Tracks teardown steps in order so a timed-out SMMUv3UnitDestroy can resume
// from where it stopped. Once HardwareStopped is reached, the controller is
// idle and no longer reads control memory, so the pool can be freed safely.
enum SMMUv3CloseProgress {
    SMMUv3CloseInitial,
    SMMUv3CloseTranslationIssued,
    SMMUv3CloseInvalidation,
    SMMUv3CloseQueuesIssued,
    SMMUv3CloseHardwareStopped
};

// One 16-byte entry in the hardware command ring.
typedef struct SMMUv3Command {
    uint64_t Words[2];
} SMMUv3Command_t;

enum SMMUv3BatchState {
    SMMUv3BatchPrepared,
    SMMUv3BatchSubmitted,
    SMMUv3BatchComplete
};

/**
 * @brief Tracks one command sequence from preparation through completion.
 *
 * A batch holds 1 to 3 commands ending with CMD_SYNC. Once submitted, its
 * contents stay unchanged across timeout retries so it is never queued twice.
 * EndPosition records the total number of commands submitted up to the end of
 * this batch, so completion stays unambiguous even if other callers advance or
 * wrap the ring buffer.
 */
typedef struct SMMUv3CommandBatch {
    SMMUv3Command_t       Commands[3];
    uint32_t              Count;
    enum SMMUv3BatchState State;
    uint64_t              EndPosition;
} SMMUv3CommandBatch_t;

/**
 * @brief Software record for one Level-1 stream table slot (covering 64 SIDs).
 *
 * Block points to the 4 KiB Level-2 page holding 64 Stream Table Entries, or
 * has Length 0 while the slot has no page. ReservedIDs is a 64-bit mask of
 * SIDs currently reserved by connections in this slot. The slot is published
 * once its Level-1 root entry (StreamRoot) is non-zero. The root entry is the
 * only record of that, and a published page stays allocated until the whole
 * unit is destroyed.
 */
typedef struct SMMUv3StreamTable {
    DMAIOMMUMemoryBlock_t Block;
    uint64_t              ReservedIDs;
} SMMUv3StreamTable_t;

// The sparse array requires an element size that is a multiple of 8 bytes.
// Keep a record at 32 bytes or less so a leaf of records stays within 4 KiB.
_Static_assert(sizeof(SMMUv3StreamTable_t) % SPARSE_ARRAY_ALIGNMENT == 0,
               "SMMUv3StreamTable_t must keep every record 8-byte aligned in a leaf");
_Static_assert(sizeof(SMMUv3StreamTable_t) * SMMUV3_STREAM_RECORDS_PER_LEAF <= 4096U,
               "a leaf of SMMUv3StreamTable_t records must fit in 4 KiB");

// Interrupt mode for an SMMUv3 unit.
enum SMMUv3InterruptMode {
    SMMUv3InterruptsDisabled = 0,
    SMMUv3InterruptsPartial,
    SMMUv3InterruptsActive
};

// One deduplicated wired interrupt line registered for an SMMUv3 unit.
typedef struct SMMUv3InterruptEntry {
    SMMUv3Unit_t* Unit;
    uint32_t      Line;
    uint32_t      Flags;
    uuid_t        Handle;
    bool          EventQueue;
    bool          GlobalError;
} SMMUv3InterruptEntry_t;

/**
 * @brief Complete software and hardware state for one SMMUv3 controller.
 *
 * Base holds the shared IOMMU unit lifecycle and the control memory pool.
 * Description is the firmware description the unit was created from.
 * SIDBits is the Stream ID width in use: the hardware width, lowered to
 * SMMUV3_MAX_SID_BITS. STRTAB_BASE_CFG.LOG2SIZE carries the same value.
 * StreamTableCount (1 << (SIDBits - 6)) is the number of Level-1 slots. It
 * sizes the Level-1 root, the capacity of StreamTables and the SID check.
 * StreamTables is a sparse array of SMMUv3StreamTable_t, indexed by slot.
 * Only SMMUv3HardwareIDsPrepare creates records (see the access rules in
 * stream.c). A slot without a record has no Level-2 page and no reserved IDs.
 * Control mirrors the latest value written to CR0. CommandsSubmitted and
 * CommandsCompleted count total commands from zero across all ring wraps
 * without resetting. EventConsumer holds the software copy of EVTQ_CONS, keeping both the ring
 * wrap bit and the overflow acknowledgement bit. StartupBatch and ShutdownBatch
 * hold the full-cache invalidation batches used during start and teardown.
 */
struct SMMUv3Unit {
    DMAIOMMUUnitBase_t        Base;
    ArmSMMUDescription_t      Description;
    enum SMMUv3StartProgress  StartProgress;
    enum SMMUv3CloseProgress  CloseProgress;
    bool                      ATSSupported;
    uint32_t                  Control;
    uint32_t                  AddressBits;
    uint32_t                  AddressEncoding;
    uint32_t                  SIDBits;
    uint32_t                  StreamTableCount;
    uint32_t                  VMIDCount;
    uint32_t                  CommandBits;
    uint32_t                  EventBits;
    uint64_t*                 VMIDs;
    sparse_array_t            StreamTables;
    DMAIOMMUPageTableConfig_t Stage2;
    DMAIOMMUMemoryBlock_t     StreamRoot;
    DMAIOMMUMemoryBlock_t     Commands;
    DMAIOMMUMemoryBlock_t     Events;
    uint64_t                  CommandsSubmitted;
    uint64_t                  CommandsCompleted;
    uint32_t                  EventConsumer;
    SMMUv3CommandBatch_t      StartupBatch;
    SMMUv3CommandBatch_t      ShutdownBatch;
    SMMUv3FaultNotifyFn       FaultNotify;
    void*                     FaultNotifyContext;
    SMMUv3InterruptEntry_t    Interrupts[2];
    uint32_t                  InterruptCount;
    uint32_t                  IrqControl;
    _Atomic(enum SMMUv3InterruptMode) InterruptMode;
};

typedef struct SMMUv3Connection SMMUv3Connection_t;

/**
 * @brief One isolated stage-2 DMA address space on an SMMUv3 unit.
 *
 * Each space holds a unique non-zero hardware VMID that tags its TLB entries.
 * Table holds the root page table, all lower-level directory pages, and the
 * count of prepared mappings. Connection is the one Stream ID connection of
 * the space, from SMMUv3HardwareIDsPrepare until SMMUv3HardwareIDsDestroy, or
 * NULL while the space has none.
 */
typedef struct SMMUv3Space {
    element_t           Link;
    SMMUv3Unit_t*       Unit;
    uint32_t            VMID;
    DMAIOMMUPageTable_t Table;
    SMMUv3Connection_t* Connection;
} SMMUv3Space_t;

/**
 * @brief Per-mapping state for installing and removing a stage-2 DMA range.
 *
 * Base is the state the shared mapping steps keep (dma/iommu/mapping.c): the
 * reserved table pages, how many bytes have leaf entries, and how far install
 * or remove got. Batch holds the VMID TLB invalidation those steps run after
 * leaves are written or cleared. A batch that timed out keeps its contents, so
 * a later remove call waits for it and never submits it twice.
 */
typedef struct SMMUv3Mapping {
    DMAIOMMUTableMapping_t Base;
    SMMUv3CommandBatch_t   Batch;
} SMMUv3Mapping_t;

// Tracks binding and unbinding a group of device Stream IDs to a space.
// Connect walks LinkTable through EnableEntry for each SID, waiting for a
// stream-table invalidation after every step. Disconnect waits for any pending
// Connect batch, switches each SID back to abort, and flushes the VMID's TLB.
enum SMMUv3ConnectionPhase {
    SMMUv3ConnectionPrepared,
    SMMUv3ConnectionLinkTable,
    SMMUv3ConnectionDisableEntry,
    SMMUv3ConnectionWriteEntry,
    SMMUv3ConnectionEnableEntry,
    SMMUv3ConnectionConnected,
    SMMUv3ConnectionWaitPending,
    SMMUv3ConnectionAbortEntries,
    SMMUv3ConnectionFlushTLB,
    SMMUv3ConnectionDisconnected
};

/**
 * @brief Reservation and connection state for a set of device Stream IDs.
 *
 * All HardwareIDs remain reserved from Prepare until Destroy, including across
 * partial or timed-out Connect and Disconnect calls. Index identifies the SID
 * currently being updated, and Batch saves that step's pending invalidation.
 */
struct SMMUv3Connection {
    SMMUv3Space_t*             Space;
    uint32_t                   Count;
    uint32_t                   Index;
    enum SMMUv3ConnectionPhase Phase;
    SMMUv3CommandBatch_t       Batch;
    uint32_t                   HardwareIDs[];
};

/**
 * @brief Submits a command batch once and waits until its final CMD_SYNC finishes.
 *
 * Hold the unit mutex. Allocates no memory. If the deadline expires first,
 * any already-submitted batch stays intact so a retry only waits for its saved
 * EndPosition instead of queuing commands a second time. An invalid consumer
 * index or hardware error marks the unit failed and returns OS_ECANCELLED.
 *
 * @param unit     SMMUv3 unit owning the command ring.
 * @param batch    Prepared or previously submitted command batch.
 * @param deadline Timeout deadline for completion.
 * @return OS_EOK on completion, OS_EINVALPARAMS for an invalid batch,
 *         OS_ETIMEOUT if the deadline expired, or OS_ECANCELLED on hardware fault.
 */
KERNELABI oserr_t KERNELAPI
SMMUv3CommandBatchRun(
    _In_    SMMUv3Unit_t*             unit,
    _InOut_ SMMUv3CommandBatch_t*     batch,
    _In_    const DMAIOMMUDeadline_t* deadline);

/**
 * @brief Fills batch with a VMID TLB invalidation followed by CMD_SYNC.
 *
 * Discards any earlier contents of batch.
 *
 * @param batch Batch structure to initialize.
 * @param vmid  Non-zero VMID whose cached translations should be flushed.
 */
KERNELABI void KERNELAPI
SMMUv3CommandBatchPrepareTLBInvalidation(
    _Out_ SMMUv3CommandBatch_t* batch,
    _In_  uint32_t              vmid);

/**
 * @brief Checks the global error registers for hardware failures.
 *
 * Hold the unit mutex. Any unacknowledged bit in GERROR marks the unit failed
 * permanently, stopping further command submissions because completion can no
 * longer be trusted.
 *
 * @param unit SMMUv3 unit to inspect.
 * @return OS_EOK if no global errors are active, or OS_ECANCELLED on failure.
 */
KERNELABI oserr_t KERNELAPI
SMMUv3FaultCheck(
    _In_ SMMUv3Unit_t* unit);

/**
 * @brief Checks global errors and turns queued event records into fault records.
 *
 * Hold the unit mutex. The event queue must have been enabled by Start. Each
 * event record read from the queue is either a device fault, which is written
 * to faults, or a unit failure, which is logged and fails the unit through
 * DMAIOMMUUnitBaseFail. See SMMUv3UnitPoll for the full rules.
 *
 * A queue overflow is acknowledged and reported as one DMAIOMMUFaultReportsLost
 * record in faults[0]. It leaves capacity - 1 slots for queued events. Queue
 * pointers that report more records than the queue holds fail the unit, and
 * nothing is read.
 *
 * @param unit     SMMUv3 unit to drain.
 * @param faults   Receives up to capacity fault records.
 * @param capacity Number of records faults can hold. Must be at least 1.
 * @param countOut Receives the number of records written. Always set.
 * @return OS_EOK if the unit is healthy, or OS_ECANCELLED if it has failed.
 *         Records written before a failure stay valid.
 */
KERNELABI oserr_t KERNELAPI
SMMUv3FaultDrain(
    _In_  SMMUv3Unit_t*    unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut);

/**
 * @brief Registers deduplicated EventQ and GError interrupts for unit.
 *
 * Sets unit->IrqControl and unit->InterruptMode based on which lines
 * registered. Does not write IRQ_CTRL. Hold the unit mutex.
 */
KERNELABI void KERNELAPI
SMMUv3FaultRegisterInterrupts(
    _In_ SMMUv3Unit_t* unit);

/**
 * @brief Unregisters any fault interrupts registered for unit and clears
 * interrupt state. Hold the unit mutex.
 */
KERNELABI void KERNELAPI
SMMUv3FaultUnregisterInterrupts(
    _In_ SMMUv3Unit_t* unit);

/**
 * @brief Connects the hooks of the shared page table builder to this SMMUv3 unit.
 *
 * Call once after unit is zeroed and its firmware description is copied.
 * Probing fills in Format, AddressLimit, and PhysicalLimit later.
 *
 * @param unit SMMUv3 unit whose Stage2 interface should be wired up.
 */
KERNELABI void KERNELAPI
SMMUv3Stage2Initialize(
    _In_ SMMUv3Unit_t* unit);

// Generic DMA IOMMU backend callbacks (contracts are defined in dma/backend.h).
// All callbacks enter with the unit mutex held. Table callbacks update page
// tables and VMID TLBs without changing device Stream ID routes. Stream
// callbacks never allocate memory after Prepare and never free mapped data RAM.
KERNELABI oserr_t KERNELAPI
SMMUv3SpaceCreate(
    _In_     void*  unitContext,
    _InOut_  void** spaceOut);

KERNELABI void KERNELAPI
SMMUv3SpaceDestroy(
    _In_     void* unitContext,
    _In_     void* space);

KERNELABI oserr_t KERNELAPI
SMMUv3MappingPrepare(
    _In_     void*                          space,
    _In_     const DMAIOMMUMappingConfig_t* config,
    _InOut_  void**                         mappingOut);

KERNELABI oserr_t KERNELAPI
SMMUv3HardwareIDsPrepare(
    _In_     void*           space,
    _In_     const uint32_t* hardwareIDs,
    _In_     uint32_t        hardwareIDCount,
    _InOut_  void**          connectionOut);

KERNELABI oserr_t KERNELAPI
SMMUv3MappingInstall(
    _In_     void*    space,
    _In_     void*    mapping,
    _In_     uint64_t timeoutNs);

KERNELABI oserr_t KERNELAPI
SMMUv3MappingRemove(
    _In_     void*    space,
    _In_     void*    mapping,
    _In_     uint64_t timeoutNs);

KERNELABI void KERNELAPI
SMMUv3MappingDestroy(
    _In_     void* space,
    _In_     void* mapping);

KERNELABI oserr_t KERNELAPI
SMMUv3HardwareIDsConnect(
    _In_     void*    space,
    _In_     void*    connection,
    _In_     uint64_t timeoutNs);

KERNELABI oserr_t KERNELAPI
SMMUv3HardwareIDsDisconnect(
    _In_     void*    space,
    _In_     void*    connection,
    _In_     uint64_t timeoutNs);

KERNELABI void KERNELAPI
SMMUv3HardwareIDsDestroy(
    _In_     void* space,
    _In_     void* connection);

#endif //!__ARM_SMMUV3_PRIVATE_H__
