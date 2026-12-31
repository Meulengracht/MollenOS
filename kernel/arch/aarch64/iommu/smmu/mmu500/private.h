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
 * MMU-500 internal records and module boundaries.
 * All mutable fields below are protected by the generic DMA unit mutex, except
 * the atomic Base.State field. Generic DMA backend callbacks enter with that
 * mutex already held.
 */

#ifndef __ARM_SMMU500_PRIVATE_H__
#define __ARM_SMMU500_PRIVATE_H__

#include <dma/iommu/deadline.h>
#include <dma/iommu/mapping.h>
#include <dma/iommu/memory.h>
#include <dma/iommu/page-table.h>
#include <dma/iommu/unit-base.h>
#include <ds/list.h>
#include <spinlock.h>
#include <stdatomic.h>

#include <arm64/smmu500.h>
#include <arm64/smmu500-fwstate.h>
#include <arm64/stage2-format.h>
#include "registers.h"

// Upper bound on context banks and stream match slots per controller, matching
// the fixed 128-slot limits in the SMMU description and MMU-500 architecture.
#define SMMU500_MAX_RESOURCES 128U

// Maximum distinct interrupt lines tracked per controller (global fault,
// configuration fault, and up to 128 context bank interrupts deduplicated).
#define SMMU500_MAX_INTERRUPTS 130U

// Fixed ring of fault snapshots captured in interrupt context before the
// fault worker thread classifies and reports them.
#define SMMU500_PENDING_FAULT_CAPACITY 32U

// Total 8-bit VMIDs (0 is reserved, 1..255 are allocatable).
#define SMMU500_VMID_COUNT 256U

// Silicon revision errata bitmask recorded during probing.
// - CACHE_LOCK: r2p0+ locks cache configuration behind ACR.CACHE_LOCK (bit 26).
// - DISABLE_CPRE: Arm errata #826419, #841119, #842869, #1047329; clear
//   CB_ACTLR.CPRE (bit 1) on every Vali-managed context bank.
// - SMRG_LIMIT_128: Qualcomm hypervisor quirk where slots >= 128 are not
//   trapped reliably; clamp SlotCount to 128.
// - TLBI_BARRIER: insert a barrier between TLBI* writes and TLBGSYNC so the
//   invalidation lands before global sync begins.
#define SMMU500_ERRATUM_CACHE_LOCK     (1U << 0)
#define SMMU500_ERRATUM_DISABLE_CPRE   (1U << 1)
#define SMMU500_ERRATUM_SMRG_LIMIT_128 (1U << 2)
#define SMMU500_ERRATUM_TLBI_BARRIER   (1U << 3)

// Tracks how far hardware initialization progressed during SMMU500UnitStart.
// Teardown checks this to skip register writes if startup never touched hardware.
enum SMMU500StartProgress {
    SMMU500NoWrites,         // Probe only. No control register has been written.
    SMMU500Initializing,     // Global controls, stream slots, or banks are being reset.
    SMMU500StartupSync,      // Initial global TLB sync was submitted and is draining.
    SMMU500StartupComplete   // Hardware reset and initial TLB sync finished cleanly.
};

// Resumable shutdown stages for SMMU500UnitDestroy when waits time out.
enum SMMU500CloseProgress {
    SMMU500CloseInitial,     // Initial entry: switch global CR0 to fault mode.
    SMMU500CloseSlots,       // Set each stream slot (up to CloseIndex) to fault.
    SMMU500CloseBanks,       // Disable each context bank (up to CloseIndex).
    SMMU500CloseSync,        // Wait for the final global TLB sync to finish.
    SMMU500CloseMemory       // Hardware stopped. Free the control memory pool next.
};

// Scope for a global TLB invalidation and sync request.
enum SMMU500SyncScope {
    SMMU500SyncVMID,         // Invalidate TLB entries tagged with one space's VMID.
    SMMU500SyncAll           // Invalidate all Non-secure non-Hyp TLB entries.
};

/**
 * @brief Saved state for one TLB invalidation and global synchronization request.
 *
 * Ticket 0 means the invalidation has not been submitted to hardware yet. Once
 * assigned, Ticket stays fixed so if another operation finishes the unit's
 * active sync before this caller retries, the caller sees its ticket is already
 * done instead of waiting on or resubmitting newer work.
 */
typedef struct SMMU500Sync {
    enum SMMU500SyncScope Scope;
    uint32_t              VMID;
    uint64_t              Ticket;
} SMMU500Sync_t;

DECL_STRUCT(SMMU500Space);
typedef struct SMMU500Connection SMMU500Connection_t;

// Hardware state of one context bank slot.
enum SMMU500ContextBankState {
    SMMU500ContextBankFree = 0,  // Available for Vali address spaces.
    SMMU500ContextBankAllocated, // Assigned to a Vali SMMU500Space_t.
    SMMU500ContextBankFirmware   // In use by firmware; never reset or polled.
};

// Tracks one hardware context bank slot.
typedef struct SMMU500Context {
    enum SMMU500ContextBankState State;
    SMMU500Space_t*              Space;
    uint32_t                     FirmwareVMID;
} SMMU500Context_t;

// Allocation state of one hardware stream match slot (SMR/S2CR pair).
enum SMMU500SlotState {
    SMMU500SlotFree = 0,         // Unused slot available for allocation.
    SMMU500SlotAllocated,        // Reserved for a Vali space.
    SMMU500SlotFirmware,         // Active firmware slot preserved during startup.
    SMMU500SlotFirmwareManaged   // Exact untranslated firmware slot taken over by Vali.
};

// Classification of a firmware-owned stream match slot.
enum SMMU500FirmwareSlotKind {
    SMMU500FirmwareSlotNone = 0,
    SMMU500FirmwareSlotUntranslated, // Bypass or bank with SCTLR.M == 0.
    SMMU500FirmwareSlotTranslating     // Translating bank or stage-2 fault bank.
};

// Tracks one hardware stream match slot (SMR/S2CR pair).
typedef struct SMMU500StreamSlot {
    enum SMMU500SlotState        State;
    uint32_t                     SID;
    uint32_t                     FirmwareSID;
    uint32_t                     FirmwareMask;
    uint32_t                     FirmwareSMR;
    uint32_t                     FirmwareS2CR;
    enum SMMU500FirmwareSlotKind FirmwareKind;
} SMMU500StreamSlot_t;

// Interrupt coverage mode for fault reporting.
enum SMMU500InterruptMode {
    SMMU500InterruptsDisabled = 0, // No interrupts registered; worker polls.
    SMMU500InterruptsPartial,      // Only some fault sources have interrupts; worker polls.
    SMMU500InterruptsActive        // Global and all managed context lines wired and enabled.
};

// Origin of a fault snapshot captured in interrupt context.
enum SMMU500FaultSource {
    SMMU500FaultSourceGlobal = 0,
    SMMU500FaultSourceContext
};

// Raw fault registers captured by the ISR before W1C acknowledgement.
typedef struct SMMU500CapturedFault {
    enum SMMU500FaultSource Source;
    uint32_t                Bank;
    uint32_t                Status;
    uint32_t                Syndrome;
    uint32_t                ExtraSyndrome;
    uint32_t                StreamID;
    uint64_t                Address;
    bool                    Write;
} SMMU500CapturedFault_t;

// One deduplicated interrupt registration covering global, config, and/or banks.
typedef struct SMMU500InterruptEntry {
    SMMU500Unit_t* Unit;
    uint32_t       Line;
    uint32_t       Flags;
    uuid_t         Handle;
    bool           GlobalFault;
    bool           ConfigFault;
    uint64_t       ContextMask[2];
} SMMU500InterruptEntry_t;

/**
 * @brief Full driver state for one MMU-500 controller unit.
 *
 * Embeds DMAIOMMUUnitBase_t for lifecycle gating, MMIO mapping, and the
 * control memory pool, and keeps the firmware Description next to it.
 * Hardware geometry fields (PageShift through OutputEncoding) are populated
 * once during probing in SMMU500UnitCreate and stay constant.
 * FaultLock serializes fault status reads/writes and PendingFaults between
 * interrupt handlers and thread-context checks/polls.
 */
struct SMMU500Unit {
    DMAIOMMUUnitBase_t             Base;            // Shared IOMMU unit lifecycle and control memory pool.
    ArmSMMUDescription_t           Description;     // Firmware description (register window, interrupts, coherency).
    enum SMMU500StartMode          StartMode;       // Reset-all or firmware-state-preserving startup.
    enum SMMU500StartProgress      StartProgress;   // Furthest point reached during hardware startup.
    enum SMMU500CloseProgress      CloseProgress;   // Next shutdown step to run or resume on retry.
    uint32_t                       CloseIndex;      // Next slot or bank index during resumable close.
    uint32_t                       PageShift;       // Register page size shift (12 for 4 KiB, 16 for 64 KiB).
    uint32_t                       ContextBase;     // Byte offset from RegisterBase to context bank 0.
    uint32_t                       ContextCount;    // Total hardware context banks reported by IDR1.
    uint32_t                       Stage2Count;     // Dedicated stage-2 bank count reported by IDR1.
    uint32_t                       HardwareSlotCount; // Raw NUMSMRG reported by IDR0 before clamping.
    uint32_t                       SlotCount;       // Usable stream match slots (clamped to 128).
    uint32_t                       SIDBits;         // Raw NUMSIDB reported by IDR0.
    uint32_t                       SIDMask;         // Bitmask of usable Stream ID bits.
    enum SMMU500StreamIdFormat     StreamIdFormat;  // Standard 15-bit or extended 16-bit EXIDS mode.
    uint32_t                       Errata;          // Active SMMU500_ERRATUM_* bitmask.
    uint32_t                       Revision;        // Architecture/minor revision byte from IDR7.
    uint32_t                       InputBits;       // Maximum device address width in bits (32..48).
    uint32_t                       OutputEncoding;  // Encoded physical address width written into VTCR.
    uint32_t                       TestSlot;        // Slot index used by __CheckSIDBits, or UINT32_MAX if none.
    uint64_t                       UsedVMIDs[SMMU500_VMID_COUNT / 64U]; // Allocated 8-bit VMIDs (bit 0 reserved).
    SMMU500Context_t*              Contexts;        // Array of ContextCount bank tracking records.
    SMMU500StreamSlot_t*           Slots;           // Array of SlotCount stream slot tracking records.
    DMAIOMMUPageTableConfig_t      Stage2;          // Hooks, format and limits for the shared page table builder.
    uint64_t                       SyncsSubmitted;  // Monotonic count of TLBGSYNC requests issued.
    uint64_t                       SyncsCompleted;  // Monotonic count of TLBGSYNC requests observed idle.
    SMMU500Sync_t                  StartupSync;     // Saved TLB sync state used at the end of startup.
    SMMU500Sync_t                  ShutdownSync;    // Saved TLB sync state used during hardware shutdown.
    Spinlock_t                     FaultLock;       // Protects fault status registers, ManagedBanks, and PendingFaults.
    SMMU500FaultNotifyFn           FaultNotify;     // Optional ISR notification callback.
    void*                          FaultNotifyContext; // Argument passed to FaultNotify.
    enum SMMU500InterruptMode      InterruptMode;   // Interrupt registration coverage mode.
    uint32_t                       InterruptCount;  // Number of deduplicated entries in Interrupts.
    uint32_t                       GlobalIrqBits;   // GFIE/GCFGFIE bits enabled in sCR0 by Vali.
    uint64_t                       ContextIrqMask[2]; // Banks with a registered context interrupt.
    uint64_t                       ManagedBanks[2]; // Active Vali-owned context banks polled by ISRs.
    SMMU500InterruptEntry_t        Interrupts[SMMU500_MAX_INTERRUPTS];
    SMMU500CapturedFault_t         PendingFaults[SMMU500_PENDING_FAULT_CAPACITY];
    uint32_t                       PendingHead;     // Index of oldest captured fault.
    uint32_t                       PendingCount;    // Number of captured faults queued.
    bool                           PendingOverflow; // True if ISR dropped faults because the ring was full.
};

/**
 * @brief Computes the MMIO byte offset of a context bank from RegisterBase.
 *
 * @param unit  MMU-500 unit whose PageShift and ContextBase were probed.
 * @param index Zero-based context bank index.
 * @return Byte offset of the bank's register page from RegisterBase.
 */
static inline uint32_t
__SMMU500ContextBankOffset(
    _In_ const SMMU500Unit_t* unit,
    _In_ uint32_t             index)
{
    return unit->ContextBase + (index << unit->PageShift);
}

/**
 * @brief Computes the MMIO byte offset of Global Register Space 1 (GR1).
 *
 * Register macros for GR1 (such as CBAR, CBA2R, and CBFRSYNRA) are relative
 * to this page rather than RegisterBase.
 *
 * @param unit MMU-500 unit whose PageShift was probed.
 * @return Byte offset of GR1 from RegisterBase.
 */
static inline uint32_t
__SMMU500GlobalPage1Offset(
    _In_ const SMMU500Unit_t* unit)
{
    return 1U << unit->PageShift;
}

// Hardware programming state of one context bank assigned to a DMA space.
enum SMMU500ContextProgress {
    SMMU500ContextUnused,      // Bank has not been programmed yet.
    SMMU500ContextProgramming, // Registers are currently being written.
    SMMU500ContextEnableSync,  // Bank enabled; waiting on initial VMID TLB sync.
    SMMU500ContextEnabled,     // Bank active and ready for stream routing.
    SMMU500ContextDisableSync, // Bank disabled; waiting on final VMID TLB sync.
    SMMU500ContextDisabled     // Bank turned off and TLB entries flushed.
};

/**
 * @brief Per-address-space state wrapping one MMU-500 context bank.
 *
 * Table holds the root page table and all shared directory pages beneath it,
 * along with the count of active mapping reservations. Shared pages stay in
 * Table until the context bank is disabled and every mapping and stream
 * connection has been destroyed.
 */
struct SMMU500Space {
    element_t                   Link;            // Entry in Base.Spaces list.
    SMMU500Unit_t*              Unit;            // Parent MMU-500 unit.
    uint32_t                    Bank;            // Assigned hardware context bank index.
    uint32_t                    VMID;            // Assigned nonzero 8-bit VMID.
    DMAIOMMUPageTable_t         Table;           // Stage-2 page table for this space.
    SMMU500Connection_t*        Connection;      // Active Stream ID connection, or NULL while none exists.
    enum SMMU500ContextProgress ContextProgress; // Current enable/disable state of Bank.
    SMMU500Sync_t               ContextSync;     // Saved TLB sync for enabling or disabling Bank.
};

/**
 * @brief Returns the nonzero VMID tagging TLB entries for a space.
 *
 * VMID 0 is reserved by the driver. In reset-all mode this is always
 * Bank + 1. In preserve-firmware mode it is allocated from free VMIDs in
 * [1, 255] so it never collides with firmware context banks.
 *
 * @param space Space whose VMID is needed.
 * @return Nonzero VMID value in [1, 255].
 */
static inline uint32_t
__SMMU500SpaceVMID(
    _In_ const SMMU500Space_t* space)
{
    return space->VMID;
}

/**
 * @brief Per-mapping state for one MMU-500 DMA mapping.
 *
 * Base is the state the shared mapping steps keep (dma/iommu/mapping.c): the
 * reserved table pages, how many bytes have leaf entries, and how far install
 * or remove got. Sync holds the VMID TLB invalidation and its ticket, which
 * those steps run after leaves are written or cleared. The ticket stays set
 * after a timeout, so a later remove call finishes the same sync.
 */
typedef struct SMMU500Mapping {
    DMAIOMMUTableMapping_t Base;
    SMMU500Sync_t          Sync;
} SMMU500Mapping_t;

// Resumable lifecycle state for connecting a space's device Stream IDs.
enum SMMU500ConnectionPhase {
    SMMU500ConnectionPrepared,     // Stream slots reserved in software; hardware untouched.
    SMMU500ConnectionContext,      // Enabling the space's context bank.
    SMMU500ConnectionRoutes,       // Writing SMR and S2CR entries up to NextRoute.
    SMMU500ConnectionSync,         // Draining global TLB sync after connecting routes.
    SMMU500ConnectionConnected,    // All Stream IDs are live and translating through Bank.
    SMMU500ConnectionFaultRoutes,  // Disconnecting: faulting slots up to NextRoute.
    SMMU500ConnectionDrain,        // Disconnecting: draining global TLB sync after faulting.
    SMMU500ConnectionDisable,      // Disconnecting: disabling the space's context bank.
    SMMU500ConnectionDisconnected  // All slots faulted, drained, and bank disabled.
};

/**
 * @brief Tracks a set of Stream IDs routed to one MMU-500 space.
 *
 * Routes pairs each device Stream ID (SID) with the hardware stream slot index
 * reserved during Prepare. NextRoute saves progress across timeout retries.
 */
struct SMMU500Connection {
    SMMU500Space_t*             Space;
    uint32_t                    RouteCount;
    uint32_t                    NextRoute;
    enum SMMU500ConnectionPhase Phase;
    SMMU500Sync_t               Sync;
    struct {
        uint32_t SID;
        uint32_t Slot;
    } Routes[];
};

/**
 * @brief Waits until any active global TLB sync on the unit finishes.
 *
 * Hold the unit mutex. Must be called before changing registers or page tables,
 * and is also used during startup before any register writes to wait for
 * pre-existing firmware maintenance to finish.
 *
 * @param unit     MMU-500 unit to check.
 * @param deadline Wait deadline initialized by DMAIOMMUDeadlineBegin.
 * @return OS_EOK when idle, OS_ETIMEOUT if deadline expires, or OS_ECANCELLED
 *         if a global fault or counter mismatch marks completion unreliable.
 */
KERNELABI oserr_t KERNELAPI
SMMU500SyncWait(
    _In_ SMMU500Unit_t*            unit,
    _In_ const DMAIOMMUDeadline_t* deadline);

/**
 * @brief Submits a TLB invalidation and waits for completion, or finishes a saved ticket.
 *
 * Hold the unit mutex. If sync already carries a ticket from an earlier
 * timed-out call, completes that ticket without submitting duplicate work. On
 * timeout, preserves the ticket and all resources so the caller can retry.
 * Unreliable completion pins resources permanently.
 *
 * @param unit     MMU-500 unit to synchronize.
 * @param sync     Sync request prepared by SMMU500SyncPrepare.
 * @param deadline Wait deadline initialized by DMAIOMMUDeadlineBegin.
 * @return OS_EOK on completion, OS_EINVALPARAMS for invalid scope or VMID,
 *         OS_ETIMEOUT on timeout, or OS_ECANCELLED if hardware failed.
 */
KERNELABI oserr_t KERNELAPI
SMMU500SyncRun(
    _In_    SMMU500Unit_t*            unit,
    _InOut_ SMMU500Sync_t*            sync,
    _In_    const DMAIOMMUDeadline_t* deadline);

/**
 * @brief Initializes a new TLB sync request without submitting it.
 *
 * The request carries Ticket 0 until SMMU500SyncRun submits it to hardware.
 *
 * @param sync  Sync record to initialize.
 * @param scope Whether to invalidate one VMID or all Non-secure entries.
 * @param vmid  Target VMID when scope is SMMU500SyncVMID (ignored otherwise).
 */
KERNELABI void KERNELAPI
SMMU500SyncPrepare(
    _Out_ SMMU500Sync_t*        sync,
    _In_  enum SMMU500SyncScope scope,
    _In_  uint32_t              vmid);

/**
 * @brief Programs and enables a space's assigned context bank.
 *
 * Hold the unit mutex. Streams must still be set to fault and DMA sources must
 * be stopped. Saves progress on timeout so retries resume cleanly.
 *
 * @param space    Space whose context bank should be enabled.
 * @param deadline Wait deadline initialized by DMAIOMMUDeadlineBegin.
 * @return OS_EOK when enabled, OS_ETIMEOUT on timeout, OS_EBUSY if the bank is
 *         in an unexpected state, or OS_ECANCELLED on hardware fault/rejection.
 */
KERNELABI oserr_t KERNELAPI
SMMU500ContextEnable(
    _In_ SMMU500Space_t*           space,
    _In_ const DMAIOMMUDeadline_t* deadline);

/**
 * @brief Disables a space's context bank and flushes its VMID from the TLB.
 *
 * Hold the unit mutex. Call only after all stream routes to the space have
 * been set to fault and drained. Saves progress on timeout.
 *
 * @param space    Space whose context bank should be disabled.
 * @param deadline Wait deadline initialized by DMAIOMMUDeadlineBegin.
 * @return OS_EOK when disabled, OS_ETIMEOUT on timeout, or OS_ECANCELLED if
 *         hardware completion became unreliable.
 */
KERNELABI oserr_t KERNELAPI
SMMU500ContextDisable(
    _In_ SMMU500Space_t*           space,
    _In_ const DMAIOMMUDeadline_t* deadline);

/**
 * @brief Checks GFSR for a unit failure without clearing any status bits.
 *
 * Hold the unit mutex. Used in wait loops and after checked writes, so it
 * reads only the global status. A device fault (USF, ICF or UUT) is left
 * latched for SMMU500FaultPoll and does not change the result. Any other
 * global fault is logged and fails the unit through DMAIOMMUUnitBaseFail. See
 * fault.c for the rules.
 *
 * @param unit MMU-500 unit to inspect.
 * @return OS_EOK if completion can still be trusted, or OS_ECANCELLED once the
 *         unit has failed through DMAIOMMUUnitBaseFail.
 */
KERNELABI oserr_t KERNELAPI
SMMU500FaultCheck(
    _In_ SMMU500Unit_t* unit);

/**
 * @brief Checks GFSR and every context bank FSR for a unit failure without
 *        clearing any status bits.
 *
 * Hold the unit mutex. Used before and after changing context banks and when
 * a TLB sync finishes. Device faults stay latched so SMMU500FaultPoll can
 * still return their records. A unit failure is logged and fails the unit
 * through DMAIOMMUUnitBaseFail.
 *
 * @param unit MMU-500 unit to inspect.
 * @return Generic unit health status from DMAIOMMUUnitCheck. OS_ECANCELLED
 *         also covers a unit failed through the generic DMA layer.
 */
KERNELABI oserr_t KERNELAPI
SMMU500FaultCheckAll(
    _In_ SMMU500Unit_t* unit);

/**
 * @brief Reads, sorts and clears the global and context bank fault status.
 *
 * Hold the unit mutex. Called only by SMMU500UnitPoll, which describes the
 * rules. Reads GFSR first, then each context bank in index order, and stops
 * reading banks once capacity records were written. Each status that shows a
 * fault is either a device fault, which writes one record, or a unit failure,
 * which is logged and fails the unit. A status is cleared only after its
 * record was written or its failure logged, and only for the bits that were
 * read, plus MULTI for a device fault.
 *
 * @param unit     MMU-500 unit to poll.
 * @param faults   Receives up to capacity fault records.
 * @param capacity Number of records faults can hold. Must be at least 1.
 * @param countOut Receives the number of records written. Always set.
 * @return Generic unit health status from DMAIOMMUUnitCheck. Records written
 *         before a failure stay valid.
 */
KERNELABI oserr_t KERNELAPI
SMMU500FaultPoll(
    _In_  SMMU500Unit_t*   unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut);

/**
 * @brief Writes a 32-bit register and verifies the masked bits read back intact.
 *
 * Hold the unit mutex. Issues a barrier before reading back so posted MMIO
 * writes settle. If any bit selected by mask differs, marks the unit failed
 * and returns OS_ECANCELLED.
 *
 * @param unit   MMU-500 unit to write.
 * @param offset Byte offset from RegisterBase.
 * @param value  32-bit value to write.
 * @param mask   Bitmask of bits that must match on readback.
 * @return OS_EOK on match and clean GFSR check, or OS_ECANCELLED on mismatch
 *         or unreliable global fault.
 */
KERNELABI oserr_t KERNELAPI
SMMU500WriteChecked(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       offset,
    _In_ uint32_t       value,
    _In_ uint32_t       mask);

/**
 * @brief Switches one stream match slot to fault mode and disables matching.
 *
 * Hold the unit mutex. Updates S2CR to fault first and verifies it before
 * clearing SMR, so an active stream can never slip into another slot or route.
 *
 * @param unit MMU-500 unit containing the slot.
 * @param slot Zero-based stream slot index.
 * @return OS_EOK on success, or OS_ECANCELLED if a register write was rejected.
 */
KERNELABI oserr_t KERNELAPI
SMMU500SlotSetFault(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       slot);

/**
 * @brief Disables global fault interrupts in sCR0 so a failed unit stops firing.
 *
 * Hold FaultLock or ensure no ISR is racing with the caller.
 *
 * @param unit MMU-500 unit whose global fault interrupt bits should be cleared.
 */
KERNELABI void KERNELAPI
SMMU500FaultDisableGlobalInterrupts(
    _In_ SMMU500Unit_t* unit);

/**
 * @brief Registers deduplicated fault interrupts for global, config, and
 *        non-firmware context banks.
 *
 * Hold the unit mutex. Sets unit->InterruptMode, GlobalIrqBits, and
 * ContextIrqMask according to which lines succeeded.
 *
 * @param unit MMU-500 unit to configure.
 */
KERNELABI void KERNELAPI
SMMU500FaultRegisterInterrupts(
    _In_ SMMU500Unit_t* unit);

/**
 * @brief Unregisters all fault interrupts previously registered for unit.
 *
 * @param unit MMU-500 unit to clean up.
 */
KERNELABI void KERNELAPI
SMMU500FaultUnregisterInterrupts(
    _In_ SMMU500Unit_t* unit);

/**
 * @brief Checks whether a specific context bank has a registered interrupt line.
 */
static inline bool
__SMMU500BankHasInterrupt(
    _In_ const SMMU500Unit_t* unit,
    _In_ uint32_t             bank)
{
    if (bank >= SMMU500_MAX_RESOURCES) {
        return false;
    }
    return (unit->ContextIrqMask[bank >> 6] & (1ULL << (bank & 63U))) != 0;
}

/**
 * @brief Connects the hooks of the shared page table builder to this MMU-500 unit.
 *
 * Call once after zeroing unit and copying Description. Hardware probing
 * fills in Format, AddressLimit, and PhysicalLimit afterward.
 *
 * @param unit MMU-500 unit to configure.
 */
KERNELABI void KERNELAPI
SMMU500Stage2Initialize(
    _In_ SMMU500Unit_t* unit);

// Generic DMA IOMMU backend callbacks wired into DMAIOMMUBackendOps_t.
// Locking, serialization, and memory lifetime contracts live in dma/backend.h.
// Table callbacks never alter hardware stream routes, and stream callbacks never
// allocate after Prepare or touch mapped data pages.
KERNELABI oserr_t KERNELAPI
SMMU500SpaceCreate(
    _In_    void*  unitContext,
    _InOut_ void** spaceOut);

KERNELABI void KERNELAPI
SMMU500SpaceDestroy(
    _In_ void* unitContext,
    _In_ void* space);

KERNELABI oserr_t KERNELAPI
SMMU500MappingPrepare(
    _In_    void*                          space,
    _In_    const DMAIOMMUMappingConfig_t* config,
    _InOut_ void**                         mappingOut);

KERNELABI oserr_t KERNELAPI
SMMU500HardwareIDsPrepare(
    _In_    void*           space,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _InOut_ void**          connectionOut);

KERNELABI oserr_t KERNELAPI
SMMU500MappingInstall(
    _In_ void*    space,
    _In_ void*    mapping,
    _In_ uint64_t timeoutNs);

KERNELABI oserr_t KERNELAPI
SMMU500MappingRemove(
    _In_ void*    space,
    _In_ void*    mapping,
    _In_ uint64_t timeoutNs);

KERNELABI void KERNELAPI
SMMU500MappingDestroy(
    _In_ void* space,
    _In_ void* mapping);

KERNELABI oserr_t KERNELAPI
SMMU500HardwareIDsConnect(
    _In_ void*    space,
    _In_ void*    connection,
    _In_ uint64_t timeoutNs);

KERNELABI oserr_t KERNELAPI
SMMU500HardwareIDsDisconnect(
    _In_ void*    space,
    _In_ void*    connection,
    _In_ uint64_t timeoutNs);

KERNELABI void KERNELAPI
SMMU500HardwareIDsDestroy(
    _In_ void* space,
    _In_ void* connection);

#endif //!__ARM_SMMU500_PRIVATE_H__
