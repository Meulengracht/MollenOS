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
 * MMU-500 fault inspection and checked register writes.
 * The unit records faults in status registers instead of a queue. GFSR holds
 * faults that belong to no context bank, and each context bank has its own
 * CB_FSR. A status register keeps the first fault until software clears it.
 * Each fault is sorted into one of two classes:
 * - A device fault: the unit refused an access that a device sent. Poll turns
 *   it into a DMAIOMMUFault_t record for the caller, and the unit stays healthy.
 * - A unit failure: the fault points at a table or register that the kernel
 *   wrote, or at the unit itself. The unit is failed permanently through
 *   DMAIOMMUUnitBaseFail, which keeps control memory allocated.
 * Only Poll clears fault bits, and it clears a device fault only after writing
 * its record. Every other check leaves the bits latched for Poll.
 */

#include "private.h"
#include <debug.h>

// Optional fields of a device fault record.
#define __FAULT_ADDRESS   0x1U // The fault address register holds the address the device used.
#define __FAULT_DIRECTION 0x2U // The syndrome register holds the direction (WNR) of the access.

/**
 * @brief Describes one fault status bit that is caused by what a device sent.
 *
 * Kind is the fault kind reported to the caller. Fields is a mask of the
 * __FAULT_* bits above. Status bits missing from these tables fail the unit.
 */
typedef struct __SMMU500DeviceFault {
    uint32_t               Bit;
    enum DMAIOMMUFaultKind Kind;
    uint32_t               Fields;
} __SMMU500DeviceFault_t;

// Global device faults. Each one describes a device access that reached no
// context bank. No address space is involved, so the record kind is NoRoute
// for all three. Section numbers refer to the SMMU v2 specification.
// - USF: no stream match slot accepted the Stream ID.
// - ICF: the Stream ID matched a slot whose route (S2CR) is set to fault
//   (section 3.8). SMMU500SlotSetFault and __ConnectRoutes in stream.c leave
//   a slot like that for a moment between their two register writes. A device
//   that sends DMA in that moment raises ICF. The kernel never routes a stream
//   to a context bank it has not set up, so ICF is read as "a device sent DMA
//   while its route was closed". The cost: a kernel bug that does route a
//   stream to a badly set up bank also raises ICF. It is then reported as
//   NoRoute and does not fail the unit. A barrier or other transaction that
//   needs no translation also goes through stream matching (section 3.8.3),
//   so a device can raise ICF without sending DMA. GFAR then holds no DMA
//   address, but the record cannot tell the two apart.
// - UUT: the device sent a kind of transaction the unit does not support.
//
// A global fault that arrives while GFSR is zero also records GFAR, GFSYNR0
// and GFSYNR1 (section 3.8.1), so USF and ICF records carry the address,
// direction and Stream ID. For an unsupported transaction, section 3.8.1
// names only GFSR. That record keeps the Stream ID from GFSYNR1 and leaves
// out the address and direction.
//
// When one status has more than one of these bits set, the first entry in
// table order picks the record fields. Entries with an address come first,
// so the record with the most detail is kept.
//
// Every other GFSR bit fails the unit. SMCF, UCBF and UCIF point at stream
// routes or context bank settings the kernel wrote. CAF means the kernel
// accessed a register that does not exist. EF is an external abort.
static const __SMMU500DeviceFault_t g_globalFaults[] = {
    { SMMU500_GFSR_USF, DMAIOMMUFaultNoRoute, __FAULT_ADDRESS | __FAULT_DIRECTION },
    { SMMU500_GFSR_ICF, DMAIOMMUFaultNoRoute, __FAULT_ADDRESS | __FAULT_DIRECTION },
    { SMMU500_GFSR_UUT, DMAIOMMUFaultNoRoute, 0 }
};

// Context bank device faults, in the order used to pick the kind when one
// snapshot has more than one bit set.
//
// Every other FSR bit fails the unit. AFF reports a page table entry with its
// access flag clear, but the kernel sets that flag in every stage 2 entry it
// writes. EF is an external abort, for example during a page table walk.
// TLBMCF and TLBLKF are problems inside the unit's own TLB. SS means a
// transaction is stalled. This driver never stalls (CB_SCTLR.CFCFG is 0) and
// never writes CB_RESUME, so a stalled transaction could wait forever.
//
// ASF has two causes. The unit checks every output address against the
// physical address size: an address from a page table entry, from a table
// walk, or the root in CB_TTBR0. The kernel wrote all of those, so that case
// fails the unit. For stage 2 only translation, the unit may also check the
// input address. When CB_FAR lies above the input address range, the device
// sent that address and the fault stays a device fault. See __AddressSizeFromTable.
static const __SMMU500DeviceFault_t g_contextFaults[] = {
    { SMMU500_FSR_TF,  DMAIOMMUFaultNoMapping,    __FAULT_ADDRESS | __FAULT_DIRECTION },
    { SMMU500_FSR_PF,  DMAIOMMUFaultPermission,   __FAULT_ADDRESS | __FAULT_DIRECTION },
    { SMMU500_FSR_ASF, DMAIOMMUFaultAddressRange, __FAULT_ADDRESS | __FAULT_DIRECTION },
    { SMMU500_FSR_UUT, DMAIOMMUFaultOther,        __FAULT_ADDRESS | __FAULT_DIRECTION }
};

/**
 * @brief Register values of one recorded fault, read before the status is cleared.
 *
 * Clearing the status lets hardware record the next fault, which overwrites
 * the address and syndrome registers. All decisions, the record and the log
 * line use this one copy. Status is GFSR or CB_FSR. Syndrome is GFSYNR0 or
 * CB_FSYNR0. StreamID comes from GFSYNR1 or CBFRSYNRA. Address is GFAR or
 * CB_FAR. Write is the WNR bit of the syndrome.
 */
typedef struct __SMMU500FaultSnapshot {
    uint32_t Status;
    uint32_t Syndrome;
    uint32_t StreamID;
    uint64_t Address;
    bool     Write;
} __SMMU500FaultSnapshot_t;

// MMIO register writes can stay buffered on the bus, or hardware/firmware can
// silently ignore writes to protected registers (such as locked fault routes).
// Force the write to land with a barrier, then read back and verify all bits
// selected by mask before trusting the unit.
oserr_t
SMMU500WriteChecked(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       offset,
    _In_ uint32_t       value,
    _In_ uint32_t       mask)
{
    uint32_t observed;

    __SMMU500Write32(unit->Base.Registers, offset, value);
    __SMMU500Barrier();

    observed = __SMMU500Read32(unit->Base.Registers, offset);
    if ((observed & mask) != (value & mask)) {
        ERROR("SMMU500WriteChecked: register %x at %llx rejected value %x (mask %x), read %x",
              offset, unit->Description.RegisterBase, value, mask, observed);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EDEVFAULT);
        return OS_ECANCELLED;
    }
    return SMMU500FaultCheck(unit);
}

// Returns the device fault entry of the first table bit set in status, or
// NULL when no bit of the table is set. Each table holds exactly the bits of
// its ORDINARY mask. The failure reason helpers treat a missing entry as a
// unit failure, so a record is only filled from a valid entry.
static const __SMMU500DeviceFault_t*
__FindDeviceFault(
    _In_ const __SMMU500DeviceFault_t* table,
    _In_ uint32_t                      count,
    _In_ uint32_t                      status)
{
    for (uint32_t index = 0; index < count; index++) {
        if ((status & table[index].Bit) != 0) {
            return &table[index];
        }
    }
    return NULL;
}

// Returns why a GFSR value fails the unit, or NULL when it is a device fault.
// entry is the result of __FindDeviceFault for status. MULTI together with
// USF, ICF or UUT is a device fault. The lost reports came from Stream IDs
// that reached no context bank, and Poll returns the one record.
static const char*
__GlobalFailureReason(
    _In_ const __SMMU500DeviceFault_t* entry,
    _In_ uint32_t                      status)
{
    if ((status & SMMU500_GFSR_W1C & ~(SMMU500_GFSR_ORDINARY | SMMU500_GFSR_MULTI)) != 0) {
        return "global fault from kernel routes, unit registers or an external abort";
    }

    // Only MULTI is left, so nothing shows who sent the lost accesses.
    if (entry == NULL) {
        return "global faults lost without a recorded fault";
    }
    return NULL;
}

// Returns true when an address size fault cannot have come from the device
// address. Stage 2 input addresses up to Stage2.AddressLimit are valid, so a
// fault on one of them was raised by an output address from a kernel table.
static bool
__AddressSizeFromTable(
    _In_ const SMMU500Unit_t*            unit,
    _In_ const __SMMU500FaultSnapshot_t* snapshot)
{
    return snapshot->Address <= unit->Stage2.AddressLimit;
}

// Returns why a context bank fault fails the unit, or NULL when it is a
// device fault. entry is the result of __FindDeviceFault for the status in
// snapshot. MULTI together with a device fault bit is a device fault. The
// bank serves one address space, so the lost faults belong to the domain of
// the recorded one.
static const char*
__ContextFailureReason(
    _In_ const SMMU500Unit_t*            unit,
    _In_ const __SMMU500DeviceFault_t*   entry,
    _In_ const __SMMU500FaultSnapshot_t* snapshot)
{
    // A stalled transaction waits inside the unit until software writes
    // CB_RESUME. This driver never does, so the unit cannot finish its work.
    if ((snapshot->Status & SMMU500_FSR_SS) != 0) {
        return "stalled transaction";
    }

    if ((snapshot->Status & SMMU500_FSR_FAULTS & ~(SMMU500_FSR_ORDINARY | SMMU500_FSR_MULTI)) != 0) {
        return "context fault from kernel tables or the unit itself";
    }

    // Only MULTI is left, so nothing describes the lost faults.
    if (entry == NULL) {
        return "context faults lost without a recorded fault";
    }

    if ((snapshot->Status & SMMU500_FSR_ASF) != 0 && __AddressSizeFromTable(unit, snapshot)) {
        return "page table entry points outside the output address size";
    }
    return NULL;
}

// Read the global fault registers into snapshot. status is the GFSR value the
// caller read first. The other registers describe the fault it shows.
static void
__ReadGlobalFault(
    _In_  SMMU500Unit_t*            unit,
    _In_  uint32_t                  status,
    _Out_ __SMMU500FaultSnapshot_t* snapshot)
{
    snapshot->Status = status;
    snapshot->Address = __SMMU500Read64(unit->Base.Registers, SMMU500_GFAR);
    snapshot->Syndrome = __SMMU500Read32(unit->Base.Registers, SMMU500_GFSYNR0);
    snapshot->StreamID = __SMMU500Read32(unit->Base.Registers, SMMU500_GFSYNR1) & SMMU500_GFSYNR1_SID;
    snapshot->Write = (snapshot->Syndrome & SMMU500_GFSYNR0_WRITE) != 0;
}

// Read the fault registers of one context bank into snapshot. status is the
// CB_FSR value the caller read first. CBFRSYNRA lives in Global Register
// Space 1, the others in the bank's own register page.
static void
__ReadContextFault(
    _In_  SMMU500Unit_t*            unit,
    _In_  uint32_t                  bank,
    _In_  uint32_t                  status,
    _Out_ __SMMU500FaultSnapshot_t* snapshot)
{
    uint32_t bankOffset = __SMMU500ContextBankOffset(unit, bank);
    uint32_t syndrome;

    snapshot->Status = status;
    snapshot->Address = __SMMU500Read64(unit->Base.Registers, bankOffset + SMMU500_CB_FAR);
    snapshot->Syndrome = __SMMU500Read32(unit->Base.Registers, bankOffset + SMMU500_CB_FSYNR0);
    syndrome = __SMMU500Read32(
        unit->Base.Registers,
        __SMMU500GlobalPage1Offset(unit) + SMMU500_CBFRSYNRA(bank)
    );
    snapshot->StreamID = syndrome & SMMU500_CBFRSYNRA_SID;
    snapshot->Write = (snapshot->Syndrome & SMMU500_FSYNR0_WRITE) != 0;
}

// Log a context bank fault that fails the unit, then fail it. The log line
// names the bank and carries the raw registers so the cause can be found.
static void
__FailForContextFault(
    _In_ SMMU500Unit_t*                  unit,
    _In_ uint32_t                        bank,
    _In_ const __SMMU500FaultSnapshot_t* snapshot,
    _In_ const char*                     reason)
{
    ERROR("__FailForContextFault: %s at %llx, bank %u, SID %u, FSR %x, FAR %llx, FSYNR0 %x",
          reason, unit->Description.RegisterBase, bank, snapshot->StreamID,
          snapshot->Status, snapshot->Address, snapshot->Syndrome);
    DMAIOMMUUnitBaseFail(&unit->Base, OS_EDEVFAULT);
}

// Fill a fault record from a device fault. Address and direction are only
// copied when the entry says the registers hold them. Code is the raw status.
static void
__FillDeviceFault(
    _In_  const __SMMU500DeviceFault_t*   entry,
    _In_  const __SMMU500FaultSnapshot_t* snapshot,
    _Out_ DMAIOMMUFault_t*                fault)
{
    fault->Kind = entry->Kind;
    fault->Flags = 0;
    fault->HardwareID = snapshot->StreamID;
    fault->Code = snapshot->Status;
    fault->DeviceAddress = 0;

    if ((entry->Fields & __FAULT_ADDRESS) != 0) {
        fault->Flags |= DMA_IOMMU_FAULT_ADDRESS;
        fault->DeviceAddress = snapshot->Address;
    }

    if ((entry->Fields & __FAULT_DIRECTION) != 0) {
        fault->Flags |= snapshot->Write ? DMA_IOMMU_FAULT_WRITE : DMA_IOMMU_FAULT_READ;
    }
}

// Write clear to a write-one-to-clear status register at offset and wait for
// the write to reach the unit before the next status read.
//
// Callers clear only the bits seen in their snapshot, so a fault that arrives
// after the read stays latched. MULTI is the exception for a device fault.
// Hardware sets MULTI only while the reported bit is still set, so a MULTI
// that arrived after the read belongs to the fault just reported. Left alone,
// it would read as lost faults with no recorded fault, which fails the unit.
static void
__ClearStatus(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       offset,
    _In_ uint32_t       clear)
{
    __SMMU500Write32(unit->Base.Registers, offset, clear);
    __SMMU500Barrier();
}

// Clear MMIO fault interrupt bits in sCR0 while keeping every other control
// bit untouched. Call with FaultLock held (or when no ISR can race).
void
SMMU500FaultDisableGlobalInterrupts(
    _In_ SMMU500Unit_t* unit)
{
    uint32_t control;

    if (unit->GlobalIrqBits == 0) {
        return;
    }

    control = __SMMU500Read32(unit->Base.Registers, SMMU500_CR0);
    __SMMU500Write32(unit->Base.Registers, SMMU500_CR0, control & ~unit->GlobalIrqBits);
    __SMMU500Barrier();
    unit->GlobalIrqBits = 0;
}

// Convert a captured snapshot into the local fault snapshot struct used by
// classification and reporting helpers.
static void
__SnapshotFromCaptured(
    _In_  const SMMU500CapturedFault_t* captured,
    _Out_ __SMMU500FaultSnapshot_t*     snapshot)
{
    snapshot->Status = captured->Status;
    snapshot->Syndrome = captured->Syndrome;
    snapshot->StreamID = captured->StreamID;
    snapshot->Address = captured->Address;
    snapshot->Write = captured->Write;
}

// Append a fault snapshot captured in interrupt context to the unit's ring.
// Hold FaultLock. Sets PendingOverflow if the ring is already full.
static void
__EnqueueCapturedFaultLocked(
    _In_ SMMU500Unit_t*                 unit,
    _In_ const SMMU500CapturedFault_t*  captured)
{
    uint32_t tail;

    if (unit->PendingCount >= SMMU500_PENDING_FAULT_CAPACITY) {
        unit->PendingOverflow = true;
        return;
    }

    tail = (unit->PendingHead + unit->PendingCount) % SMMU500_PENDING_FAULT_CAPACITY;
    unit->PendingFaults[tail] = *captured;
    unit->PendingCount++;
}

// Pop the oldest captured fault snapshot from the unit's ring.
// Hold FaultLock.
static bool
__DequeueCapturedFaultLocked(
    _In_  SMMU500Unit_t*           unit,
    _Out_ SMMU500CapturedFault_t*  capturedOut)
{
    if (unit->PendingCount == 0) {
        return false;
    }

    *capturedOut = unit->PendingFaults[unit->PendingHead];
    unit->PendingHead = (unit->PendingHead + 1U) % SMMU500_PENDING_FAULT_CAPACITY;
    unit->PendingCount--;
    return true;
}

// Inspects queued ISR snapshots (without removing them) for any fatal unit
// failure so FaultCheck/FaultCheckAll catch failures even after the ISR
// cleared the hardware status register. Hold FaultLock.
static bool
__FindPendingFailureLocked(
    _In_  SMMU500Unit_t*           unit,
    _In_  bool                     includeContext,
    _Out_ SMMU500CapturedFault_t*  failureOut,
    _Out_ const char**             reasonOut)
{
    for (uint32_t i = 0; i < unit->PendingCount; i++) {
        uint32_t                      index = (unit->PendingHead + i) % SMMU500_PENDING_FAULT_CAPACITY;
        const SMMU500CapturedFault_t* captured = &unit->PendingFaults[index];
        __SMMU500FaultSnapshot_t      snapshot;
        const __SMMU500DeviceFault_t* entry;
        const char*                   reason;

        if (captured->Source == SMMU500FaultSourceContext && !includeContext) {
            continue;
        }

        __SnapshotFromCaptured(captured, &snapshot);
        if (captured->Source == SMMU500FaultSourceGlobal) {
            entry = __FindDeviceFault(g_globalFaults, SIZEOF_ARRAY(g_globalFaults), snapshot.Status);
            reason = __GlobalFailureReason(entry, snapshot.Status);
        } else {
            entry = __FindDeviceFault(g_contextFaults, SIZEOF_ARRAY(g_contextFaults), snapshot.Status);
            reason = __ContextFailureReason(unit, entry, &snapshot);
        }

        if (reason != NULL) {
            *failureOut = *captured;
            *reasonOut = reason;
            return true;
        }
    }
    return false;
}

// Log a captured global fault and fail the unit permanently.
static void
__FailForCapturedGlobal(
    _In_ SMMU500Unit_t*                 unit,
    _In_ const SMMU500CapturedFault_t*  captured,
    _In_ const char*                    reason)
{
    ERROR("__FailForGlobalFault: %s at %llx, SID %u, GFSR %x, GFAR %llx, GFSYNR0 %x, GFSYNR2 %x",
          reason, unit->Description.RegisterBase, captured->StreamID, captured->Status,
          captured->Address, captured->Syndrome, captured->ExtraSyndrome);
    DMAIOMMUUnitBaseFail(&unit->Base, OS_EDEVFAULT);
    SMMU500FaultDisableGlobalInterrupts(unit);
}

// Log a captured context bank fault and fail the unit permanently.
static void
__FailForCapturedContext(
    _In_ SMMU500Unit_t*                 unit,
    _In_ const SMMU500CapturedFault_t*  captured,
    _In_ const char*                    reason)
{
    ERROR("__FailForContextFault: %s at %llx, bank %u, SID %u, FSR %x, FAR %llx, FSYNR0 %x",
          reason, unit->Description.RegisterBase, captured->Bank, captured->StreamID,
          captured->Status, captured->Address, captured->Syndrome);
    DMAIOMMUUnitBaseFail(&unit->Base, OS_EDEVFAULT);
    SMMU500FaultDisableGlobalInterrupts(unit);
}

// Capture and acknowledge a pending global fault inside the ISR so
// level-triggered global/config fault lines de-assert immediately.
// Hold FaultLock.
static bool
__CaptureGlobalFaultLocked(
    _In_ SMMU500Unit_t* unit)
{
    __SMMU500FaultSnapshot_t      snapshot;
    SMMU500CapturedFault_t        captured;
    const __SMMU500DeviceFault_t* entry;
    const char*                   reason;
    uint32_t                      status;
    uint32_t                      clearMask;

    status = __SMMU500Read32(unit->Base.Registers, SMMU500_GFSR);
    if ((status & SMMU500_GFSR_W1C) == 0) {
        return false;
    }

    __ReadGlobalFault(unit, status, &snapshot);
    captured.Source = SMMU500FaultSourceGlobal;
    captured.Bank = 0;
    captured.Status = snapshot.Status;
    captured.Syndrome = snapshot.Syndrome;
    captured.ExtraSyndrome = __SMMU500Read32(unit->Base.Registers, SMMU500_GFSYNR2);
    captured.StreamID = snapshot.StreamID;
    captured.Address = snapshot.Address;
    captured.Write = snapshot.Write;

    __EnqueueCapturedFaultLocked(unit, &captured);

    entry = __FindDeviceFault(g_globalFaults, SIZEOF_ARRAY(g_globalFaults), status);
    reason = __GlobalFailureReason(entry, status);
    clearMask = status & SMMU500_GFSR_W1C;
    if (reason == NULL) {
        clearMask |= SMMU500_GFSR_MULTI;
    }
    __ClearStatus(unit, SMMU500_GFSR, clearMask);
    return true;
}

// Capture and acknowledge a pending fault on one Vali-managed context bank
// inside the ISR. If the bank reports FSR.SS (stalled transaction), clearing
// CB_SCTLR.CFIE prevents a level-triggered interrupt storm because software
// does not resume stalled transactions. Hold FaultLock.
static bool
__CaptureContextFaultLocked(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       bank)
{
    uint32_t                      bankOffset = __SMMU500ContextBankOffset(unit, bank);
    __SMMU500FaultSnapshot_t      snapshot;
    SMMU500CapturedFault_t        captured;
    const __SMMU500DeviceFault_t* entry;
    const char*                   reason;
    uint32_t                      status;
    uint32_t                      clearMask;
    uint32_t                      control;

    status = __SMMU500Read32(unit->Base.Registers, bankOffset + SMMU500_CB_FSR);
    if ((status & SMMU500_FSR_FAULTS) == 0) {
        return false;
    }

    __ReadContextFault(unit, bank, status, &snapshot);
    captured.Source = SMMU500FaultSourceContext;
    captured.Bank = bank;
    captured.Status = snapshot.Status;
    captured.Syndrome = snapshot.Syndrome;
    captured.ExtraSyndrome = 0;
    captured.StreamID = snapshot.StreamID;
    captured.Address = snapshot.Address;
    captured.Write = snapshot.Write;

    __EnqueueCapturedFaultLocked(unit, &captured);

    if ((status & SMMU500_FSR_SS) != 0) {
        control = __SMMU500Read32(unit->Base.Registers, bankOffset + SMMU500_CB_SCTLR);
        __SMMU500Write32(unit->Base.Registers, bankOffset + SMMU500_CB_SCTLR, control & ~SMMU500_SCTLR_CFIE);
        __SMMU500Barrier();
    }

    entry = __FindDeviceFault(g_contextFaults, SIZEOF_ARRAY(g_contextFaults), status);
    reason = __ContextFailureReason(unit, entry, &snapshot);
    clearMask = status & SMMU500_FSR_W1C;
    if (reason == NULL) {
        clearMask |= SMMU500_FSR_MULTI;
    }
    __ClearStatus(unit, bankOffset + SMMU500_CB_FSR, clearMask);
    return true;
}

// Kernel interrupt handler for one deduplicated MMU-500 SPI line.
// Runs in interrupt context without acquiring the unit mutex.
static irqstatus_t
__SMMU500InterruptHandler(
    _In_ InterruptFunctionTable_t* functions,
    _In_ void*                     context)
{
    SMMU500InterruptEntry_t* entry = context;
    SMMU500Unit_t*           unit = entry->Unit;
    bool                     handled = false;

    (void)functions;

    SpinlockAcquireIrq(&unit->FaultLock);
    if (entry->GlobalFault || entry->ConfigFault) {
        if (__CaptureGlobalFaultLocked(unit)) {
            handled = true;
        }
    }

    for (uint32_t word = 0; word < 2U; word++) {
        uint64_t mask = entry->ContextMask[word] & unit->ManagedBanks[word];

        while (mask != 0) {
            uint32_t bit = (uint32_t)__builtin_ctzll(mask);
            uint32_t bank = word * 64U + bit;

            if (bank < unit->ContextCount && __CaptureContextFaultLocked(unit, bank)) {
                handled = true;
            }
            mask &= mask - 1ULL;
        }
    }
    SpinlockReleaseIrq(&unit->FaultLock);

    if (handled && unit->FaultNotify != NULL) {
        unit->FaultNotify(unit->FaultNotifyContext);
    }
    return handled ? IRQSTATUS_HANDLED : IRQSTATUS_NOT_HANDLED;
}

// Find an existing interrupt entry for line, or allocate a new one in
// unit->Interrupts. Returns NULL if the table is full.
static SMMU500InterruptEntry_t*
__GetOrAddInterruptEntry(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       line,
    _In_ uint32_t       flags)
{
    SMMU500InterruptEntry_t* entry;

    for (uint32_t i = 0; i < unit->InterruptCount; i++) {
        if (unit->Interrupts[i].Line == line) {
            return &unit->Interrupts[i];
        }
    }

    if (unit->InterruptCount >= SMMU500_MAX_INTERRUPTS) {
        return NULL;
    }

    entry = &unit->Interrupts[unit->InterruptCount++];
    entry->Unit = unit;
    entry->Line = line;
    entry->Flags = flags;
    entry->Handle = UUID_INVALID;
    entry->GlobalFault = false;
    entry->ConfigFault = false;
    entry->ContextMask[0] = 0;
    entry->ContextMask[1] = 0;
    return entry;
}

void
SMMU500FaultRegisterInterrupts(
    _In_ SMMU500Unit_t* unit)
{
    bool                     haveGlobal = false;
    bool                     haveConfig = false;
    uint32_t                 expectedBanks = 0;
    uint32_t                 wiredBanks = 0;
    SMMU500InterruptEntry_t* entry;

    unit->InterruptCount = 0;
    unit->GlobalIrqBits = 0;
    unit->ContextIrqMask[0] = 0;
    unit->ContextIrqMask[1] = 0;
    unit->InterruptMode = SMMU500InterruptsDisabled;

    if (unit->FaultNotify == NULL) {
        return;
    }

    if (unit->Description.Mmu500.GlobalFault.Line != 0 &&
        unit->Description.Mmu500.GlobalFault.Line != UINT32_MAX) {
        entry = __GetOrAddInterruptEntry(
            unit,
            unit->Description.Mmu500.GlobalFault.Line,
            unit->Description.Mmu500.GlobalFault.Flags
        );
        if (entry != NULL) {
            entry->GlobalFault = true;
        }
    }

    if (unit->Description.Mmu500.ConfigurationFault.Line != 0 &&
        unit->Description.Mmu500.ConfigurationFault.Line != UINT32_MAX) {
        entry = __GetOrAddInterruptEntry(
            unit,
            unit->Description.Mmu500.ConfigurationFault.Line,
            unit->Description.Mmu500.ConfigurationFault.Flags
        );
        if (entry != NULL) {
            entry->ConfigFault = true;
        }
    }

    for (uint32_t bank = 0; bank < unit->ContextCount; bank++) {
        const ArmSMMUInterrupt_t* irq;

        if (unit->Contexts[bank].State == SMMU500ContextBankFirmware) {
            continue;
        }

        expectedBanks++;
        if (bank >= unit->Description.Mmu500.ContextInterruptCount) {
            continue;
        }

        irq = &unit->Description.Mmu500.ContextInterrupts[bank];
        if (irq->Line == 0 || irq->Line == UINT32_MAX) {
            continue;
        }

        entry = __GetOrAddInterruptEntry(unit, irq->Line, irq->Flags);
        if (entry != NULL) {
            entry->ContextMask[bank >> 6] |= 1ULL << (bank & 63U);
        }
    }

    for (uint32_t i = 0; i < unit->InterruptCount; i++) {
        InterruptDescriptor_t descriptor = { 0 };
        uuid_t                id;

        entry = &unit->Interrupts[i];
        descriptor.Line = (int)entry->Line;
        descriptor.Pin = INTERRUPT_NONE;
        descriptor.Vectors[0] = INTERRUPT_NONE;
        descriptor.AcpiConform = entry->Flags | INTERRUPT_ACPICONFORM_SHAREABLE;
        descriptor.Context = entry;
        descriptor.ResourceTable.Handler = __SMMU500InterruptHandler;

        id = __SMMU500InterruptRegister(&descriptor, INTERRUPT_KERNEL);
        if (id == UUID_INVALID) {
            WARNING("SMMU500FaultRegisterInterrupts: registering line %u at %llx failed",
                    entry->Line, unit->Description.RegisterBase);
            continue;
        }

        entry->Handle = id;
        if (entry->GlobalFault) {
            haveGlobal = true;
        }
        if (entry->ConfigFault) {
            haveConfig = true;
        }
        unit->ContextIrqMask[0] |= entry->ContextMask[0];
        unit->ContextIrqMask[1] |= entry->ContextMask[1];
    }

    for (uint32_t bank = 0; bank < unit->ContextCount; bank++) {
        if (unit->Contexts[bank].State != SMMU500ContextBankFirmware &&
            __SMMU500BankHasInterrupt(unit, bank)) {
            wiredBanks++;
        }
    }

    if (haveGlobal) {
        unit->GlobalIrqBits |= SMMU500_CR0_GFIE;
    }
    if (haveConfig) {
        unit->GlobalIrqBits |= SMMU500_CR0_GCFGFIE;
    }

    if (haveGlobal && wiredBanks == expectedBanks) {
        unit->InterruptMode = SMMU500InterruptsActive;
        DEBUG("SMMU500FaultRegisterInterrupts: unit %llx using interrupts (%u lines, %u banks)",
              unit->Description.RegisterBase, unit->InterruptCount, wiredBanks);
    } else if (haveGlobal || haveConfig || wiredBanks != 0) {
        unit->InterruptMode = SMMU500InterruptsPartial;
        WARNING("SMMU500FaultRegisterInterrupts: unit %llx has partial interrupts (global %u, config %u, "
                "%u of %u banks), falling back to polling",
                unit->Description.RegisterBase, haveGlobal ? 1U : 0U, haveConfig ? 1U : 0U,
                wiredBanks, expectedBanks);
    } else {
        unit->InterruptMode = SMMU500InterruptsDisabled;
        WARNING("SMMU500FaultRegisterInterrupts: unit %llx has no registered fault interrupts, "
                "falling back to polling",
                unit->Description.RegisterBase);
    }
}

void
SMMU500FaultUnregisterInterrupts(
    _In_ SMMU500Unit_t* unit)
{
    for (uint32_t i = 0; i < unit->InterruptCount; i++) {
        SMMU500InterruptEntry_t* entry = &unit->Interrupts[i];
        oserr_t                  status;

        if (entry->Handle == UUID_INVALID) {
            continue;
        }

        status = __SMMU500InterruptUnregister(entry->Handle);
        if (status != OS_EOK) {
            WARNING("SMMU500FaultUnregisterInterrupts: unregistering line %u at %llx failed: %u",
                    entry->Line, unit->Description.RegisterBase, status);
        }
        entry->Handle = UUID_INVALID;
    }

    unit->InterruptCount = 0;
    unit->GlobalIrqBits = 0;
    unit->ContextIrqMask[0] = 0;
    unit->ContextIrqMask[1] = 0;
    unit->InterruptMode = SMMU500InterruptsDisabled;
}

oserr_t
SMMU500FaultCheck(
    _In_ SMMU500Unit_t* unit)
{
    __SMMU500FaultSnapshot_t      snapshot;
    SMMU500CapturedFault_t        captured;
    const __SMMU500DeviceFault_t* entry;
    uint32_t                      status;
    const char*                   reason;

    // A failed unit stays failed, so there is nothing more to decide.
    if (DMAIOMMUUnitBaseIsUnreliable(&unit->Base)) {
        return OS_ECANCELLED;
    }

    // Device faults stay latched so Poll can return their records. Only a
    // unit failure is acted on here. Also check snapshots captured by an ISR
    // that already acknowledged GFSR.
    SpinlockAcquireIrq(&unit->FaultLock);
    if (__FindPendingFailureLocked(unit, false, &captured, &reason)) {
        __FailForCapturedGlobal(unit, &captured, reason);
        SpinlockReleaseIrq(&unit->FaultLock);
        return OS_ECANCELLED;
    }

    status = __SMMU500Read32(unit->Base.Registers, SMMU500_GFSR);
    if ((status & SMMU500_GFSR_W1C) == 0) {
        SpinlockReleaseIrq(&unit->FaultLock);
        return OS_EOK;
    }

    entry = __FindDeviceFault(g_globalFaults, SIZEOF_ARRAY(g_globalFaults), status);
    reason = __GlobalFailureReason(entry, status);
    if (reason != NULL) {
        __ReadGlobalFault(unit, status, &snapshot);
        captured.Source = SMMU500FaultSourceGlobal;
        captured.Bank = 0;
        captured.Status = snapshot.Status;
        captured.Syndrome = snapshot.Syndrome;
        captured.ExtraSyndrome = __SMMU500Read32(unit->Base.Registers, SMMU500_GFSYNR2);
        captured.StreamID = snapshot.StreamID;
        captured.Address = snapshot.Address;
        captured.Write = snapshot.Write;
        __FailForCapturedGlobal(unit, &captured, reason);
        SpinlockReleaseIrq(&unit->FaultLock);
        return OS_ECANCELLED;
    }
    SpinlockReleaseIrq(&unit->FaultLock);
    return OS_EOK;
}

// Check one context bank for a unit failure without clearing anything.
static void
__CheckContextFault(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       bank)
{
    uint32_t                      bankOffset = __SMMU500ContextBankOffset(unit, bank);
    __SMMU500FaultSnapshot_t      snapshot;
    const __SMMU500DeviceFault_t* entry;
    uint32_t                      status;
    const char*                   reason;

    SpinlockAcquireIrq(&unit->FaultLock);
    status = __SMMU500Read32(unit->Base.Registers, bankOffset + SMMU500_CB_FSR);
    if ((status & SMMU500_FSR_FAULTS) == 0) {
        SpinlockReleaseIrq(&unit->FaultLock);
        return;
    }

    __ReadContextFault(unit, bank, status, &snapshot);
    entry = __FindDeviceFault(g_contextFaults, SIZEOF_ARRAY(g_contextFaults), status);
    reason = __ContextFailureReason(unit, entry, &snapshot);
    if (reason != NULL) {
        __FailForContextFault(unit, bank, &snapshot, reason);
        SMMU500FaultDisableGlobalInterrupts(unit);
    }
    SpinlockReleaseIrq(&unit->FaultLock);
}

oserr_t
SMMU500FaultCheckAll(
    _In_ SMMU500Unit_t* unit)
{
    SMMU500CapturedFault_t captured;
    const char*            reason;
    oserr_t                status;

    status = SMMU500FaultCheck(unit);
    if (status != OS_EOK) {
        return status;
    }

    SpinlockAcquireIrq(&unit->FaultLock);
    if (__FindPendingFailureLocked(unit, true, &captured, &reason)) {
        if (captured.Source == SMMU500FaultSourceGlobal) {
            __FailForCapturedGlobal(unit, &captured, reason);
        } else {
            __FailForCapturedContext(unit, &captured, reason);
        }
        SpinlockReleaseIrq(&unit->FaultLock);
        return OS_ECANCELLED;
    }
    SpinlockReleaseIrq(&unit->FaultLock);

    for (uint32_t bank = 0; bank < unit->ContextCount && !DMAIOMMUUnitBaseIsUnreliable(&unit->Base); bank++) {
        // Firmware-owned banks are never judged or touched by Vali.
        if (unit->Contexts[bank].State == SMMU500ContextBankFirmware) {
            continue;
        }
        __CheckContextFault(unit, bank);
    }
    return DMAIOMMUUnitCheck(unit->Base.Backend);
}

// Read and clear the global fault status. A device fault fills fault and
// returns true. A unit failure is logged, fails the unit and returns false.
static bool
__PollGlobalFault(
    _In_  SMMU500Unit_t*   unit,
    _Out_ DMAIOMMUFault_t* fault)
{
    __SMMU500FaultSnapshot_t      snapshot;
    SMMU500CapturedFault_t        captured;
    const __SMMU500DeviceFault_t* entry;
    uint32_t                      status;
    const char*                   reason;

    SpinlockAcquireIrq(&unit->FaultLock);
    status = __SMMU500Read32(unit->Base.Registers, SMMU500_GFSR);
    if ((status & SMMU500_GFSR_W1C) == 0) {
        SpinlockReleaseIrq(&unit->FaultLock);
        return false;
    }

    __ReadGlobalFault(unit, status, &snapshot);
    captured.Source = SMMU500FaultSourceGlobal;
    captured.Bank = 0;
    captured.Status = snapshot.Status;
    captured.Syndrome = snapshot.Syndrome;
    captured.ExtraSyndrome = __SMMU500Read32(unit->Base.Registers, SMMU500_GFSYNR2);
    captured.StreamID = snapshot.StreamID;
    captured.Address = snapshot.Address;
    captured.Write = snapshot.Write;

    entry = __FindDeviceFault(g_globalFaults, SIZEOF_ARRAY(g_globalFaults), status);
    reason = __GlobalFailureReason(entry, status);
    if (reason != NULL) {
        __FailForCapturedGlobal(unit, &captured, reason);
        __ClearStatus(unit, SMMU500_GFSR, status & SMMU500_GFSR_W1C);
        SpinlockReleaseIrq(&unit->FaultLock);
        return false;
    }

    __FillDeviceFault(entry, &snapshot, fault);
    __ClearStatus(unit, SMMU500_GFSR, (status & SMMU500_GFSR_W1C) | SMMU500_GFSR_MULTI);
    SpinlockReleaseIrq(&unit->FaultLock);
    return true;
}

// Read and clear the fault status of one context bank. A device fault fills
// fault and returns true. A unit failure is logged, fails the unit and
// returns false. A bank without a fault returns false and is not written.
static bool
__PollContextFault(
    _In_  SMMU500Unit_t*   unit,
    _In_  uint32_t         bank,
    _Out_ DMAIOMMUFault_t* fault)
{
    uint32_t                      statusOffset = __SMMU500ContextBankOffset(unit, bank) + SMMU500_CB_FSR;
    __SMMU500FaultSnapshot_t      snapshot;
    const __SMMU500DeviceFault_t* entry;
    uint32_t                      status;
    const char*                   reason;

    SpinlockAcquireIrq(&unit->FaultLock);
    status = __SMMU500Read32(unit->Base.Registers, statusOffset);
    if ((status & SMMU500_FSR_FAULTS) == 0) {
        SpinlockReleaseIrq(&unit->FaultLock);
        return false;
    }

    __ReadContextFault(unit, bank, status, &snapshot);
    entry = __FindDeviceFault(g_contextFaults, SIZEOF_ARRAY(g_contextFaults), status);
    reason = __ContextFailureReason(unit, entry, &snapshot);
    if (reason != NULL) {
        __FailForContextFault(unit, bank, &snapshot, reason);
        SMMU500FaultDisableGlobalInterrupts(unit);
        __ClearStatus(unit, statusOffset, status & SMMU500_FSR_W1C);
        SpinlockReleaseIrq(&unit->FaultLock);
        return false;
    }

    __FillDeviceFault(entry, &snapshot, fault);
    __ClearStatus(unit, statusOffset, (status & SMMU500_FSR_W1C) | SMMU500_FSR_MULTI);
    SpinlockReleaseIrq(&unit->FaultLock);
    return true;
}

// Drain snapshots captured by ISRs before polling live registers.
static uint32_t
__DrainPendingFaults(
    _In_  SMMU500Unit_t*   unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity)
{
    uint32_t count = 0;

    SpinlockAcquireIrq(&unit->FaultLock);
    if (unit->PendingOverflow && count < capacity) {
        unit->PendingOverflow = false;
        faults[count++] = (DMAIOMMUFault_t) {
            .Kind = DMAIOMMUFaultReportsLost,
            .Flags = 0,
            .HardwareID = 0,
            .Code = 0,
            .DeviceAddress = 0
        };
    }

    while (count < capacity) {
        SMMU500CapturedFault_t        captured;
        __SMMU500FaultSnapshot_t      snapshot;
        const __SMMU500DeviceFault_t* entry;
        const char*                   reason;

        if (!__DequeueCapturedFaultLocked(unit, &captured)) {
            break;
        }

        __SnapshotFromCaptured(&captured, &snapshot);
        if (captured.Source == SMMU500FaultSourceGlobal) {
            entry = __FindDeviceFault(g_globalFaults, SIZEOF_ARRAY(g_globalFaults), snapshot.Status);
            reason = __GlobalFailureReason(entry, snapshot.Status);
            if (reason != NULL) {
                __FailForCapturedGlobal(unit, &captured, reason);
                continue;
            }
        } else {
            entry = __FindDeviceFault(g_contextFaults, SIZEOF_ARRAY(g_contextFaults), snapshot.Status);
            reason = __ContextFailureReason(unit, entry, &snapshot);
            if (reason != NULL) {
                __FailForCapturedContext(unit, &captured, reason);
                continue;
            }
        }

        __FillDeviceFault(entry, &snapshot, &faults[count++]);
    }
    SpinlockReleaseIrq(&unit->FaultLock);
    return count;
}

oserr_t
SMMU500FaultPoll(
    _In_  SMMU500Unit_t*   unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    uint32_t count = 0;

    // Drain any faults already captured and acknowledged by interrupt handlers.
    count = __DrainPendingFaults(unit, faults, capacity);

    // Check live global status if output buffer still has room.
    if (count < capacity && __PollGlobalFault(unit, &faults[count])) {
        count++;
    }

    // Banks are read in index order. Firmware-owned banks are skipped. Once
    // faults is full, the remaining banks are not read, so their status stays
    // latched for the next call.
    for (uint32_t bank = 0; bank < unit->ContextCount && count < capacity; bank++) {
        if (unit->Contexts[bank].State == SMMU500ContextBankFirmware) {
            continue;
        }
        if (__PollContextFault(unit, bank, &faults[count])) {
            count++;
        }
    }

    if (DMAIOMMUUnitBaseIsUnreliable(&unit->Base)) {
        SpinlockAcquireIrq(&unit->FaultLock);
        SMMU500FaultDisableGlobalInterrupts(unit);
        SpinlockReleaseIrq(&unit->FaultLock);
    }

    *countOut = count;
    return DMAIOMMUUnitCheck(unit->Base.Backend);
}
