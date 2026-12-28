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
 * Intel VT-d internal records and the calls shared by the files of the
 * backend (unit.c, queue.c, table.c, context.c and fault.c).
 *
 * Locking rule:
 * Except for Base.State (which is atomic), every mutable field in these
 * records is protected by Base.Backend's unit mutex. Generic DMA callbacks
 * enter with that mutex held, and the native unit calls in unit.c and fault.c
 * take it before they call into the other files.
 */

#ifndef __VTD_PRIVATE_H__
#define __VTD_PRIVATE_H__

#include <dma/iommu/deadline.h>
#include <dma/iommu/mapping.h>
#include <dma/iommu/memory.h>
#include <dma/iommu/page-table.h>
#include <dma/iommu/unit-base.h>

#include <x86/vtd.h>
#include "registers.h"

// Size of the table memory pool of one unit, 2 MiB (docs/iommu-patch-5b.md,
// D4). It holds the root table, the invalidation queue, the page of queue
// status words, one context table for each PCI bus with a connected device
// (256 at most), and the page tables of the unit's domains.
#define VTD_MEMORY_POOL_SIZE 0x200000U

// Entries of the invalidation queue. 256 entries of 16 bytes fill one 4 KiB
// page (QS 0 in VTD_QUEUE_ADDRESS). Linux uses the same length.
#define VTD_QUEUE_LENGTH 256U

// The most entries that may wait in the queue at once. The unit sees an empty
// queue when its head equals the tail, so a completely full queue would look
// empty. One entry always stays free.
#define VTD_QUEUE_CAPACITY (VTD_QUEUE_LENGTH - 1U)

// The most invalidation entries in one batch. The wait entry that ends every
// batch is added when the batch is submitted and is not counted here.
#define VTD_BATCH_MAX_DESCRIPTORS 2U

// Values of a queue status word. A wait entry makes the unit write
// VTD_QUEUE_STATUS_DONE to the status word of its queue index. The backend
// writes VTD_QUEUE_STATUS_WAITING there before it submits the wait entry.
#define VTD_QUEUE_STATUS_WAITING 0U
#define VTD_QUEUE_STATUS_DONE    1U

// PCI buses of one segment. The root table has one entry for each.
#define VTD_BUS_COUNT 256U

// Device and function numbers on one bus (32 devices of 8 functions). A
// context table has one entry for each.
#define VTD_FUNCTIONS_PER_BUS 256U

// The highest requester ID. A requester ID is the 16-bit PCI bus, device and
// function number: the bus in bits 15:8, the device and function in bits 7:0.
#define VTD_MAX_REQUESTER_ID 0xFFFFU

// The domain ID of every pass through entry of a unit. No address space gets it.
// VTDUnitSetPassThrough marks it as used before the unit starts, when no address
// space can exist yet, so it is always free then. Linux keeps the same ID back for
// its pass through entries (FLPT_DEFAULT_DID).
#define VTD_PASS_THROUGH_DOMAIN_ID 1U

// The most requester IDs one connection may hold. It keeps the duplicate
// check of VTDHardwareIDsPrepare short and its list of new context tables on
// the stack small. The SMMU backends use the same limit.
#define VTD_MAX_HARDWARE_IDS 256U

// How far VTDUnitStart got with its register writes. Each "Issued" state
// means the register was written, though the unit may not have answered yet.
// VTDUnitDestroy reads this to finish a pending command before it writes the
// global command register again, and to know what it has to turn off.
enum VTDStartProgress {
    VTDNoWrites,                // No register written. Firmware state is untouched.
    VTDFaultsCleared,           // Fault interrupt masked, old fault records cleared.
    VTDQueueEnableIssued,       // Queue address and queue on were written.
    VTDRootPointerIssued,       // Root table address and the root pointer command were written.
    VTDStartupInvalidation,     // The global invalidations were submitted.
    VTDTranslationEnableIssued, // Translation on was written.
    VTDStartupComplete          // Translation is on.
};

// Teardown steps in order, so a VTDUnitDestroy that timed out can go on from
// where it stopped. Once HardwareStopped is reached, the unit reads no memory
// of the pool, so the pool can be freed.
enum VTDCloseProgress {
    VTDCloseInitial,
    VTDCloseTranslationIssued,
    VTDCloseInvalidation,
    VTDCloseQueueIssued,
    VTDCloseHardwareStopped
};

// One 16-byte entry of the invalidation queue.
typedef struct VTDDescriptor {
    uint64_t Words[2];
} VTDDescriptor_t;

// Where a batch is on its way through the queue.
enum VTDBatchState {
    VTDBatchPrepared,  // Entries are filled in, nothing is in the queue.
    VTDBatchSubmitted, // The entries and the wait entry are in the queue.
    VTDBatchComplete   // The unit has written the status word of the wait entry.
};

/**
 * @brief One set of invalidation entries, from preparation to completion.
 *
 * Descriptors holds 1 to VTD_BATCH_MAX_DESCRIPTORS invalidation entries.
 * VTDQueueBatchRun adds one wait entry after them when it submits the batch.
 * Once submitted, a batch stays unchanged across timeouts, so it is never put
 * in the queue twice. EndPosition is the number of entries submitted to the
 * queue up to and including this batch's wait entry. It tells when the batch
 * is done, also after other batches moved the queue on and wrapped it.
 */
typedef struct VTDBatch {
    VTDDescriptor_t    Descriptors[VTD_BATCH_MAX_DESCRIPTORS];
    uint32_t           Count;
    enum VTDBatchState State;
    uint64_t           EndPosition;
} VTDBatch_t;

// Where the context table of one PCI bus is.
enum VTDContextTableState {
    VTDContextTableMissing,   // No page. The root entry of the bus is empty.
    VTDContextTableAllocated, // Page taken from the pool and zeroed. The root entry is still empty.
    VTDContextTableLinked     // The root entry points to the page. It stays so until the unit is destroyed.
};

/**
 * @brief The context table of one PCI bus and the requester IDs reserved on it.
 *
 * Block is the 4 KiB context table page while State is Allocated or Linked,
 * and has length 0 while State is Missing. Reserved has one bit for each
 * device and function number on the bus (bits 7:0 of the requester ID). A set
 * bit means a connection holds that requester ID, from VTDHardwareIDsPrepare
 * until VTDHardwareIDsDestroy. A function that is passed through is not
 * reserved, so its connection can be prepared as any other. A page is allocated
 * by VTDHardwareIDsPrepare and linked into the root table by
 * VTDHardwareIDsConnect. The start does both for the buses of the pass through
 * list. A page is freed only when the unit is destroyed, because the unit may
 * have read it.
 */
typedef struct VTDContextTable {
    enum VTDContextTableState State;
    DMAIOMMUMemoryBlock_t     Block;
    uint64_t                  Reserved[VTD_FUNCTIONS_PER_BUS / 64U];
} VTDContextTable_t;

// Where a function of the pass through list is. It only moves forward, so a
// function that was connected once is never passed through again.
enum VTDPassThroughState {
    VTDPassThroughListed,   // The unit has not started. The function has no context entry.
    VTDPassThroughPresent,  // Its pass through entry is present. The function reaches all memory.
    VTDPassThroughClearing, // A connect cleared the present bit. The unit may still have the entry cached.
    VTDPassThroughEnded     // The unit dropped the entry, and the entry is empty.
};

/**
 * @brief The functions that a unit passes through until their first connect.
 *
 * Firmware still uses these functions when the unit starts. The first Count
 * entries of RequesterIDs and States are filled. Both have the same order.
 * Count is 0 for a unit that got no list.
 */
typedef struct VTDPassThrough {
    uint32_t                 Count;
    uint16_t                 RequesterIDs[VTD_MAX_PASS_THROUGH];
    enum VTDPassThroughState States[VTD_MAX_PASS_THROUGH];
} VTDPassThrough_t;

/**
 * @brief Software and hardware state of one VT-d unit.
 *
 * Base holds the shared unit lifecycle and the table memory pool.
 * Description is the firmware description the unit was created from.
 *
 * Read from the registers at create:
 * - Version, Capability and ExtendedCapability are the raw register values.
 * - CoherentWalks is true when the unit reads its tables through the CPU
 *   caches. When false, every table write is flushed with X86CacheFlushRange.
 * - CachingMode is true when the unit may cache entries that are not present.
 * - DrainReads and DrainWrites are true when IOTLB invalidations can wait for
 *   reads and writes in flight.
 * - TableLevels (3 or 4) and TableBits (39 or 48) give the depth of the page
 *   tables. AddressLimit is the highest device address: the smaller of the
 *   table width and the widest address the unit translates. PhysicalLimit is
 *   the highest physical address the unit can reach (from HostAddressWidth).
 * - DomainCount is the number of domain IDs (16 to 65536).
 * - FaultRecordOffset and FaultRecordCount give the fault recording
 *   registers: offset from the window start in bytes, and their number.
 *
 * Start and teardown state:
 * - StartProgress and CloseProgress record the steps of start and teardown.
 * - PendingStatusMask and PendingStatusValue are the global status bit that
 *   the last global command write waits for, and the value it waits for. The
 *   mask is zero when no command was written.
 * - RootTable, Queue and QueueStatus are the pages of the pool that the unit
 *   reads or writes: the root table, the 256 queue entries, and the status
 *   words of wait entries (one 32-bit word for each queue index).
 * - QueueSubmitted counts the queue entries written since start, and
 *   QueueCompleted the entries known to be done. Both count from zero and
 *   never wrap. The queue index of an entry is its count modulo
 *   VTD_QUEUE_LENGTH.
 * - StartupBatch and ShutdownBatch hold the global invalidations of start and
 *   teardown.
 *
 * Address spaces and devices (table.c, context.c):
 * - DomainIDs is a bitmap with one bit for each of the DomainCount domain
 *   IDs, allocated at create. A set bit means an address space uses the ID.
 *   Bit 0 is set at create and never cleared, so domain ID 0 is never given
 *   out: a unit in caching mode tags the "not present" answers it caches with
 *   it (docs/iommu-patch-5b.md, D7). A unit with a pass through list also has
 *   the bit of VTD_PASS_THROUGH_DOMAIN_ID set for good.
 * - PassThrough lists the functions that keep untranslated DMA from the start
 *   of the unit until their first connect
 *   (docs/iommu-passthrough-until-connect.md).
 * - Tables is the configuration the shared page table builder uses for every
 *   address space of the unit: the format of 3 or 4 levels, the limits, the
 *   pool, and the flush call for units whose walks are not coherent.
 * - ContextTables holds the context table and the reserved requester IDs of
 *   each PCI bus, indexed by the bus number.
 */
struct VTDUnit {
    DMAIOMMUUnitBase_t        Base;
    VTDDescription_t          Description;
    uint32_t                  Version;
    uint64_t                  Capability;
    uint64_t                  ExtendedCapability;
    bool                      CoherentWalks;
    bool                      CachingMode;
    bool                      DrainReads;
    bool                      DrainWrites;
    uint32_t                  TableLevels;
    uint32_t                  TableBits;
    uint64_t                  AddressLimit;
    uint64_t                  PhysicalLimit;
    uint32_t                  DomainCount;
    uint32_t                  FaultRecordOffset;
    uint32_t                  FaultRecordCount;
    enum VTDStartProgress     StartProgress;
    enum VTDCloseProgress     CloseProgress;
    uint32_t                  PendingStatusMask;
    uint32_t                  PendingStatusValue;
    DMAIOMMUMemoryBlock_t     RootTable;
    DMAIOMMUMemoryBlock_t     Queue;
    DMAIOMMUMemoryBlock_t     QueueStatus;
    uint64_t                  QueueSubmitted;
    uint64_t                  QueueCompleted;
    VTDBatch_t                StartupBatch;
    VTDBatch_t                ShutdownBatch;
    uint64_t*                 DomainIDs;
    VTDPassThrough_t          PassThrough;
    DMAIOMMUPageTableConfig_t Tables;
    VTDContextTable_t         ContextTables[VTD_BUS_COUNT];
};

typedef struct VTDConnection VTDConnection_t;

/**
 * @brief One DMA address space of a VT-d unit: a domain.
 *
 * DomainID tags the unit's cached translations of the space (1 to
 * DomainCount - 1). Table is the second-level page table of the space.
 * Connection is the one requester ID connection of the space, from
 * VTDHardwareIDsPrepare until VTDHardwareIDsDestroy, or NULL while the space
 * has none. A space holds at most one connection with every requester of the
 * space, as the generic DMA layer prepares it (dma/connection.c) and as the
 * SMMU backends require. Link puts the space in the unit's list of spaces.
 */
typedef struct VTDSpace {
    element_t           Link;
    VTDUnit_t*          Unit;
    uint16_t            DomainID;
    DMAIOMMUPageTable_t Table;
    VTDConnection_t*    Connection;
} VTDSpace_t;

/**
 * @brief One mapping of an address space.
 *
 * Base is the state the shared mapping steps keep (dma/iommu/mapping.c): the
 * reserved table pages, how many bytes have leaf entries, and how far install
 * or remove got. Batch holds the IOTLB invalidation of the domain that those
 * steps run after the leaves are written or cleared. A batch that timed out
 * keeps its entries, so a later remove waits for it and never submits it
 * twice.
 */
typedef struct VTDMapping {
    DMAIOMMUTableMapping_t Base;
    VTDBatch_t             Batch;
} VTDMapping_t;

// Steps of a connection, in the order they happen. Connect and disconnect
// keep the step they stopped at, so disconnect can go on after a timeout of
// either call. The steps that write entries never stop halfway, as they do
// not wait, so they have no phase of their own.
enum VTDConnectionPhase {
    VTDConnectionPrepared,              // IDs reserved and context table pages allocated. No entry of the space
                                        // written.
    VTDConnectionInvalidatePassThrough, // Connecting: present bits of pass through entries cleared, invalidating
                                        // requester Index. No entry of the space written.
    VTDConnectionInvalidateNew,         // Connecting: entries written, invalidating requester Index.
    VTDConnectionConnected,             // Every requester translates through the space.
    VTDConnectionInvalidateOld,         // Disconnecting: present bits cleared, invalidating requester Index.
    VTDConnectionDisconnected           // Every entry is cleared and invalidated. The requesters are blocked.
};

/**
 * @brief The requester IDs of one connection and how far it got.
 *
 * RequesterIDs holds Count IDs, copied at prepare. They stay reserved in the
 * unit's context table records until VTDHardwareIDsDestroy, also across
 * connect and disconnect calls that stopped. Index is the requester whose
 * invalidation runs in Batch during the three invalidation phases.
 */
struct VTDConnection {
    VTDSpace_t*             Space;
    enum VTDConnectionPhase Phase;
    uint32_t                Index;
    VTDBatch_t              Batch;
    uint32_t                Count;
    uint16_t                RequesterIDs[];
};

/**
 * @brief Checks the fault status register for errors of the invalidation queue.
 *
 * Hold the unit mutex. A set IQE, ICE or ITE bit means the unit refused a
 * queue entry or a device did not answer an invalidation. Completions of the
 * queue can then no longer be trusted, so the unit is failed permanently
 * through DMAIOMMUUnitBaseFail. The bits are left set. A unit that already
 * failed returns OS_ECANCELLED without reading a register.
 *
 * @param unit VT-d unit to check.
 * @return OS_EOK when no queue error is set, or OS_ECANCELLED once the unit
 *         has failed.
 */
KERNELABI oserr_t KERNELAPI
VTDQueueCheck(
    _In_ VTDUnit_t* unit);

/**
 * @brief Fills batch with a global context cache and a global IOTLB invalidation.
 *
 * Afterwards the unit has dropped everything it cached about devices and
 * translations. Used at start and at teardown. Discards any earlier content
 * of batch.
 *
 * @param unit  VT-d unit. Its drain support selects the drain bits.
 * @param batch Batch to fill.
 */
KERNELABI void KERNELAPI
VTDQueueBatchPrepareGlobal(
    _In_  VTDUnit_t*  unit,
    _Out_ VTDBatch_t* batch);

/**
 * @brief Fills batch with an IOTLB invalidation for one domain.
 *
 * Drops the cached translations of the domain, after reads and writes in
 * flight are done where the unit supports that. Used after the leaves of a
 * mapping are written or cleared (docs/iommu-patch-5b.md, D7). Discards any
 * earlier content of batch.
 *
 * @param unit     VT-d unit. Its drain support selects the drain bits.
 * @param batch    Batch to fill.
 * @param domainID Domain ID, 1 to DomainCount - 1.
 */
KERNELABI void KERNELAPI
VTDQueueBatchPrepareDomain(
    _In_  VTDUnit_t*  unit,
    _Out_ VTDBatch_t* batch,
    _In_  uint16_t    domainID);

/**
 * @brief Fills batch with a context cache invalidation for one device and an
 * IOTLB invalidation for a domain.
 *
 * Used after the context entry of a requester was written or cleared
 * (docs/iommu-patch-5b.md, D8). The unit drops the context cache entry of the
 * requester that is tagged with contextDomainID, and every cached translation
 * of domainID. The two domain IDs differ after a context entry became present:
 * what the unit may have cached before is a "not present" answer, which a unit
 * in caching mode tags with domain ID 0. Discards any earlier content of
 * batch.
 *
 * @param unit            VT-d unit. Its drain support selects the drain bits.
 * @param batch           Batch to fill.
 * @param requesterID     PCI requester ID (bus, device and function) of the device.
 * @param contextDomainID Domain ID of the cached context entry to drop, 0 to DomainCount - 1.
 * @param domainID        Domain ID whose translations are dropped, 1 to DomainCount - 1.
 */
KERNELABI void KERNELAPI
VTDQueueBatchPrepareDevice(
    _In_  VTDUnit_t*  unit,
    _Out_ VTDBatch_t* batch,
    _In_  uint16_t    requesterID,
    _In_  uint16_t    contextDomainID,
    _In_  uint16_t    domainID);

/**
 * @brief Submits a batch once, with a wait entry after it, and waits until
 * the unit has done the wait entry.
 *
 * Hold the unit mutex. Allocates no memory. The queue must be on. While it
 * waits, the call reads the status word of the wait entry and checks the
 * fault status register for queue errors (VTDQueueCheck).
 *
 * If the deadline expires first, a submitted batch stays as it is, and a
 * later call with the same batch only waits for its EndPosition instead of
 * putting it in the queue again. A batch that found no room in the queue
 * stays prepared. A queue error, or a status word with a value the backend
 * never asked for, fails the unit and returns OS_ECANCELLED.
 *
 * @param unit     VT-d unit whose queue runs the batch.
 * @param batch    Prepared or submitted batch.
 * @param deadline Time budget of the operation.
 * @return OS_EOK when the batch is done, OS_EINVALPARAMS for an invalid batch
 *         or a queue that does not exist, OS_ETIMEOUT if the deadline expired,
 *         or OS_ECANCELLED if the unit has failed.
 */
KERNELABI oserr_t KERNELAPI
VTDQueueBatchRun(
    _In_    VTDUnit_t*                unit,
    _InOut_ VTDBatch_t*               batch,
    _In_    const DMAIOMMUDeadline_t* deadline);

/**
 * @brief Fills in the page table configuration of the unit (unit->Tables).
 *
 * Call once from VTDUnitCreate, after the probe set TableLevels, the limits
 * and CoherentWalks. Picks the 3 or 4 level format, and sets the flush call
 * when the unit's table walks are not coherent.
 *
 * @param unit Probed VT-d unit.
 */
KERNELABI void KERNELAPI
VTDTableInitialize(
    _In_ VTDUnit_t* unit);

/**
 * @brief Writes a range of table memory back from the CPU caches, if the
 * unit's walks need that.
 *
 * Does nothing for a unit whose table walks are coherent. Otherwise calls
 * X86CacheFlushRange. The unit create checked that the CPU has clflush and
 * mfence.
 *
 * @param unit    VT-d unit whose tables changed.
 * @param address First byte of the table memory that changed.
 * @param length  Number of bytes that changed.
 */
KERNELABI void KERNELAPI
VTDTableFlush(
    _In_ VTDUnit_t*  unit,
    _In_ const void* address,
    _In_ size_t      length);

/**
 * @brief Writes the pass through entry of every function in the unit's list.
 *
 * Allocates and links the context table of each bus of the list. Does nothing
 * for a unit without a list. Hold the unit mutex. Call it from the start of the
 * unit, after the root table was allocated and before its address is written to
 * the unit. The unit reads none of these tables until then.
 *
 * On failure the tables that were allocated stay with the unit, and
 * VTDUnitDestroy frees them.
 *
 * @param unit VT-d unit that is being started.
 * @return OS_EOK on success, or an error from the table memory pool.
 */
KERNELABI oserr_t KERNELAPI
VTDPassThroughWriteEntries(
    _In_ VTDUnit_t* unit);

// Generic DMA IOMMU backend callbacks. Their contracts are defined in
// dma/backend.h, and all of them enter with the unit mutex held. VTDUnitCreate
// registers them with the shared DMA layer. The space and mapping calls are
// in table.c, the hardware ID calls in context.c.

// Allocates an address space: a nonzero domain ID from the unit's bitmap
// (domain ID 0 is never given out) and the root page of a 3 or 4 level table
// (D7). Writes nothing the unit can see.
KERNELABI oserr_t KERNELAPI
VTDSpaceCreate(
    _In_     void*  unitContext,
    _InOut_  void** spaceOut);

// Frees an address space with software cleanup only, and releases its
// domain ID.
KERNELABI void KERNELAPI
VTDSpaceDestroy(
    _In_     void* unitContext,
    _In_     void* space);

// Reserves the table pages of a mapping. Read and write bits follow the
// direction exactly, so a write-only mapping stays write-only (D7).
KERNELABI oserr_t KERNELAPI
VTDMappingPrepare(
    _In_     void*                          space,
    _In_     const DMAIOMMUMappingConfig_t* config,
    _InOut_  void**                         mappingOut);

// Reserves the requester IDs of a connection and allocates the context table
// page of each bus that has none. An ID above 0xFFFF is refused. Changes
// nothing a device can see (D8).
KERNELABI oserr_t KERNELAPI
VTDHardwareIDsPrepare(
    _In_     void*           space,
    _In_     const uint32_t* hardwareIDs,
    _In_     uint32_t        hardwareIDCount,
    _InOut_  void**          connectionOut);

// Writes the leaves of a mapping, then invalidates the IOTLB of the whole
// domain and waits (D7).
KERNELABI oserr_t KERNELAPI
VTDMappingInstall(
    _In_     void*    space,
    _In_     void*    mapping,
    _In_     uint64_t timeoutNs);

// Clears the leaves of a mapping, then invalidates the IOTLB of the whole
// domain with draining and waits (D7).
KERNELABI oserr_t KERNELAPI
VTDMappingRemove(
    _In_     void*    space,
    _In_     void*    mapping,
    _In_     uint64_t timeoutNs);

// Frees a mapping record and the reserved table pages it still holds.
KERNELABI void KERNELAPI
VTDMappingDestroy(
    _In_     void* space,
    _In_     void* mapping);

// Links new context tables into the root table and writes the context entry
// of each requester, then invalidates each device in the context cache and
// the domain in the IOTLB, and waits (D8). A requester that is passed through
// has its old entry removed first, which is an invalidation and a wait of its
// own (docs/iommu-passthrough-until-connect.md, T4).
KERNELABI oserr_t KERNELAPI
VTDHardwareIDsConnect(
    _In_     void*    space,
    _In_     void*    connection,
    _In_     uint64_t timeoutNs);

// Clears the context entry of each requester, then sends the same two
// invalidations with draining and waits. The requesters are blocked again
// afterwards (D8).
KERNELABI oserr_t KERNELAPI
VTDHardwareIDsDisconnect(
    _In_     void*    space,
    _In_     void*    connection,
    _In_     uint64_t timeoutNs);

// Releases the requester ID reservations. Context tables stay linked until
// the unit is destroyed (D8).
KERNELABI void KERNELAPI
VTDHardwareIDsDestroy(
    _In_     void* space,
    _In_     void* connection);

#endif //!__VTD_PRIVATE_H__
