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
 * Intel VT-d unit probe, start and checked teardown
 * (docs/iommu-patch-5b.md, D3).
 *
 * The unit translates device addresses through tables in RAM. Its root table
 * is one page of 256 entries, one for each PCI bus. A root entry points to the
 * context table of the bus, whose entries name the page table and domain of
 * each device on that bus. A root table with no entries blocks every device.
 *
 * VTDReadFirmwareState tells what firmware left running and what the unit can
 * do, before a unit is created. Probe reads the capability registers. Neither
 * writes anything. Start brings up the invalidation queue and an empty root
 * table, and turns translation on. Teardown turns translation and the queue off
 * before it frees their memory. VTDUnitStop only turns translation off, right
 * before the machine powers off or resets.
 * VTDUnitSetPassThrough names functions that firmware still uses. The start then
 * writes an entry for each of them that lets its DMA through untranslated, so
 * they are not blocked before their first connect
 * (docs/iommu-passthrough-until-connect.md).
 * The caller must stop all DMA through the unit before it starts or tears it
 * down.
 */

#define __MODULE "VTD"

#include <x86/cpu.h>
#include <x86/device.h>
#include <debug.h>
#include <heap.h>
#include <stdio.h>
#include <string.h>

#include "private.h"

// The narrowest and widest host address width a description may give, in
// bits. Below 12 bits not even one page of memory could be reached.
#define __MIN_HOST_ADDRESS_WIDTH 12U
#define __MAX_HOST_ADDRESS_WIDTH 64U

// Characters of one function in a log line, " ff:1f.7".
#define __FUNCTION_TEXT_LENGTH 8U

// Callbacks registered with the generic DMA layer. They are defined in
// table.c and context.c.
static const DMAIOMMUBackendOps_t g_operations = {
    .CreateSpace = VTDSpaceCreate,
    .DestroySpace = VTDSpaceDestroy,
    .PrepareMapping = VTDMappingPrepare,
    .InstallMapping = VTDMappingInstall,
    .RemoveMapping = VTDMappingRemove,
    .DestroyMapping = VTDMappingDestroy,
    .PrepareHardwareIDs = VTDHardwareIDsPrepare,
    .ConnectHardwareIDs = VTDHardwareIDsConnect,
    .DisconnectHardwareIDs = VTDHardwareIDsDisconnect,
    .DestroyHardwareIDs = VTDHardwareIDsDestroy
};

// Names of the start steps for log lines, indexed by enum VTDStartProgress.
static const char* g_startSteps[] = {
    "before the first register write",
    "clearing faults",
    "turning the queue on",
    "setting the root table",
    "the global invalidations",
    "turning translation on",
    "done"
};

// Names of the teardown steps for log lines, indexed by enum VTDCloseProgress.
static const char* g_closeSteps[] = {
    "finishing the start",
    "turning translation off",
    "the last queue wait",
    "turning the queue off",
    "done"
};

_Static_assert(sizeof(g_startSteps) / sizeof(g_startSteps[0]) == VTDStartupComplete + 1,
               "g_startSteps needs one name for each enum VTDStartProgress value");
_Static_assert(sizeof(g_closeSteps) / sizeof(g_closeSteps[0]) == VTDCloseHardwareStopped + 1,
               "g_closeSteps needs one name for each enum VTDCloseProgress value");

// Whether a global command turns its function on or off.
enum __VTDSwitch {
    __VTDSwitchOn,
    __VTDSwitchOff
};

// Returns the highest address of a width in bits, also for 64 bits.
static uint64_t
__AddressLimit(
    _In_ uint32_t bits)
{
    return bits >= 64U ? UINT64_MAX : (1ULL << bits) - 1ULL;
}

// Checks the description before anything is mapped. The DMAR decoder already
// enforces these rules, so a failure here means the caller built a wrong
// description.
static oserr_t
__CheckDescription(
    _In_ const VTDDescription_t* description)
{
    if (description->RegisterBase == 0 ||
        (description->RegisterBase & (VTD_REGISTER_MIN_SIZE - 1U)) != 0 ||
        description->RegisterLength < VTD_REGISTER_MIN_SIZE ||
        description->RegisterLength - 1U > UINT64_MAX - description->RegisterBase) {
        ERROR("__CheckDescription: invalid register window %llx, length %llx",
              description->RegisterBase, description->RegisterLength);
        return OS_EINVALPARAMS;
    }

    if (description->HostAddressWidth < __MIN_HOST_ADDRESS_WIDTH ||
        description->HostAddressWidth > __MAX_HOST_ADDRESS_WIDTH) {
        ERROR("__CheckDescription: invalid host address width %u at %llx",
              (uint32_t)description->HostAddressWidth, description->RegisterBase);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Fills the ability fields of a report from its two capability registers. When
// both read as all ones, no unit answers, and every bit would look set.
static void
__DescribeAbilities(
    _InOut_ VTDFirmwareReport_t* report)
{
    uint64_t capability = report->Capability;
    uint64_t extendedCapability = report->ExtendedCapability;

    if (capability == UINT64_MAX && extendedCapability == UINT64_MAX) {
        return;
    }

    report->CapabilitiesValid = true;
    report->HasQueue = (extendedCapability & VTD_ECAP_QUEUED) != 0;
    report->Walks3Levels = (capability & VTD_CAP_TABLE_39BIT) != 0;
    report->Walks4Levels = (capability & VTD_CAP_TABLE_48BIT) != 0;
    report->NeedsBufferFlush = (capability & VTD_CAP_WRITE_BUFFER) != 0;
    report->PassesThrough = (extendedCapability & VTD_ECAP_PASS_THROUGH) != 0;
    report->DrainsReads = (capability & VTD_CAP_DRAIN_READ) != 0;
    report->DrainsWrites = (capability & VTD_CAP_DRAIN_WRITE) != 0;
}

oserr_t
VTDReadFirmwareState(
    _In_  const VTDDescription_t* description,
    _Out_ VTDFirmwareReport_t*    reportOut)
{
    VTDFirmwareReport_t report = { 0 };
    uintptr_t           registers;
    uint32_t            globalStatus;
    uint32_t            protectedMemory;
    oserr_t             status;

    if (description == NULL || reportOut == NULL) {
        ERROR("VTDReadFirmwareState: missing description or output pointer");
        return OS_EINVALPARAMS;
    }

    status = __CheckDescription(description);
    if (status != OS_EOK) {
        return status;
    }

    registers = X86MapDevice(description->RegisterBase, description->RegisterLength);
    if (registers == 0) {
        ERROR("VTDReadFirmwareState: mapping registers at %llx failed", description->RegisterBase);
        return OS_EOOM;
    }

    // A window without a unit behind it reads as all ones. The low 23 bits of
    // the global status register are reserved and read as zero on a real unit,
    // so this must be checked before any bit is used.
    globalStatus = __VTDRead32(registers, VTD_GLOBAL_STATUS);
    if (globalStatus == UINT32_MAX) {
        ERROR("VTDReadFirmwareState: the global status register at %llx reads as all ones",
              description->RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    protectedMemory = __VTDRead32(registers, VTD_PROTECTED_MEMORY);
    report.GlobalStatus = globalStatus;
    report.Capability = __VTDRead64(registers, VTD_CAPABILITY);
    report.ExtendedCapability = __VTDRead64(registers, VTD_EXTENDED_CAPABILITY);
    report.TranslationOn = (globalStatus & VTD_GLOBAL_TRANSLATION) != 0;
    report.QueueOn = (globalStatus & VTD_GLOBAL_QUEUE) != 0;
    report.RemappingOn = (globalStatus & VTD_GLOBAL_REMAPPING) != 0;
    report.ProtectedMemoryOn =
        (protectedMemory & (VTD_PROTECTED_MEMORY_ENABLE | VTD_PROTECTED_MEMORY_STATUS)) != 0;
    __DescribeAbilities(&report);

    // Translation comes first. With it on, the devices behind the unit depend
    // on firmware tables, whatever else is on.
    if (report.TranslationOn) {
        report.State = VTDFirmwareTranslating;
    } else if (report.QueueOn || report.RemappingOn || report.ProtectedMemoryOn) {
        report.State = VTDFirmwareInUse;
    } else {
        report.State = VTDFirmwareIdle;
    }
    *reportOut = report;

    TRACE("VTDReadFirmwareState: unit %llx, global status %x, protected memory %x",
          description->RegisterBase, globalStatus, protectedMemory);
    return OS_EOK;
}

// Applies the refusals of D3 to the capability registers. Each refusal logs
// its own reason, so a refused unit can be diagnosed from the boot log.
static oserr_t
__CheckHardwareSupport(
    _In_ VTDUnit_t* unit)
{
    uint64_t capability = unit->Capability;
    uint64_t faultEnd = unit->FaultRecordOffset + (uint64_t)unit->FaultRecordCount * VTD_FAULT_RECORD_SIZE;

    // A window without a unit behind it reads as all ones. Linux refuses
    // such a unit the same way (dmar_validate_one_drhd).
    if (capability == UINT64_MAX && unit->ExtendedCapability == UINT64_MAX) {
        ERROR("__CheckHardwareSupport: the capability registers at %llx read as all ones",
              unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    if ((unit->ExtendedCapability & VTD_ECAP_QUEUED) == 0) {
        ERROR("__CheckHardwareSupport: the unit at %llx has no invalidation queue",
              unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    if ((capability & (VTD_CAP_TABLE_39BIT | VTD_CAP_TABLE_48BIT)) == 0) {
        ERROR("__CheckHardwareSupport: the unit at %llx walks neither 3 nor 4 level tables, capability %llx",
              unit->Description.RegisterBase, capability);
        return OS_ENOTSUPPORTED;
    }

    if ((capability & VTD_CAP_WRITE_BUFFER) != 0) {
        ERROR("__CheckHardwareSupport: the unit at %llx needs write buffer flushes",
              unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    if ((capability & VTD_CAP_DOMAINS_MASK) > VTD_CAP_DOMAINS_MAX) {
        ERROR("__CheckHardwareSupport: the unit at %llx reports a domain count field of %u",
              unit->Description.RegisterBase, (uint32_t)(capability & VTD_CAP_DOMAINS_MASK));
        return OS_ENOTSUPPORTED;
    }

    // The offset field holds 10 bits and the count 8 bits, so faultEnd is
    // below 20 KiB and can't overflow.
    if (faultEnd > unit->Description.RegisterLength) {
        ERROR("__CheckHardwareSupport: %u fault records at offset %x lie outside the register window "
              "of %llx bytes at %llx",
              unit->FaultRecordCount, unit->FaultRecordOffset,
              unit->Description.RegisterLength, unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    // A unit that does not read its tables through the CPU caches needs every
    // table write flushed with clflush, with mfence before and after.
    if ((unit->ExtendedCapability & VTD_ECAP_COHERENT) == 0 &&
        CpuHasFeatures(0, CPUID_FEAT_EDX_CLF | CPUID_FEAT_EDX_SSE2) != OS_EOK) {
        ERROR("__CheckHardwareSupport: the unit at %llx needs cache flushes, and the CPU has no clflush and mfence",
              unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Reads the registers that describe the unit, without writing anything, and
// keeps what the later steps and slices need.
static oserr_t
__ProbeHardware(
    _In_ VTDUnit_t* unit)
{
    uint32_t widestAddress;
    oserr_t  status;

    unit->Version = __VTDRead32(unit->Base.Registers, VTD_VERSION);
    unit->Capability = __VTDRead64(unit->Base.Registers, VTD_CAPABILITY);
    unit->ExtendedCapability = __VTDRead64(unit->Base.Registers, VTD_EXTENDED_CAPABILITY);
    TRACE("__ProbeHardware: unit %llx, version %u.%u, capability %llx, extended capability %llx, status %x",
          unit->Description.RegisterBase,
          (unit->Version >> VTD_VERSION_MAJOR_SHIFT) & VTD_VERSION_FIELD_MASK,
          unit->Version & VTD_VERSION_FIELD_MASK,
          unit->Capability, unit->ExtendedCapability,
          __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS));

    // The fault recording registers are checked against the window below.
    unit->FaultRecordOffset = (uint32_t)((unit->Capability >> VTD_CAP_FAULT_OFFSET_SHIFT) &
        VTD_CAP_FAULT_OFFSET_MASK) * VTD_FAULT_RECORD_SIZE;
    unit->FaultRecordCount = (uint32_t)((unit->Capability >> VTD_CAP_FAULT_COUNT_SHIFT) &
        VTD_CAP_FAULT_COUNT_MASK) + 1U;

    status = __CheckHardwareSupport(unit);
    if (status != OS_EOK) {
        return status;
    }

    // 4 level tables cover 48 address bits and 3 level tables 39. With both,
    // the backend takes 4 levels (D3).
    if ((unit->Capability & VTD_CAP_TABLE_48BIT) != 0) {
        unit->TableLevels = 4;
        unit->TableBits = 48;
    } else {
        unit->TableLevels = 3;
        unit->TableBits = 39;
    }

    // The device address limit is the smaller of the table width and the
    // widest address the unit translates (D7).
    widestAddress = (uint32_t)((unit->Capability >> VTD_CAP_WIDTH_SHIFT) & VTD_CAP_WIDTH_MASK) + 1U;
    unit->AddressLimit = __AddressLimit(widestAddress < unit->TableBits ? widestAddress : unit->TableBits);
    unit->PhysicalLimit = __AddressLimit(unit->Description.HostAddressWidth);

    unit->CoherentWalks = (unit->ExtendedCapability & VTD_ECAP_COHERENT) != 0;
    unit->CachingMode = (unit->Capability & VTD_CAP_CACHING_MODE) != 0;
    unit->DrainReads = (unit->Capability & VTD_CAP_DRAIN_READ) != 0;
    unit->DrainWrites = (unit->Capability & VTD_CAP_DRAIN_WRITE) != 0;
    unit->DomainCount = 1U << (4U + 2U * (uint32_t)(unit->Capability & VTD_CAP_DOMAINS_MASK));
    return OS_EOK;
}

// Allocates the domain ID bitmap, one bit for each domain ID. DomainCount is
// at most 65536 (the probe refuses a larger domain count field), so the bitmap
// is at most 8 KiB. Bit 0 is set and never cleared, so domain ID 0 is never
// given out (D7).
static oserr_t
__AllocateDomainIDs(
    _In_ VTDUnit_t* unit)
{
    size_t bytes = ((unit->DomainCount + 63U) / 64U) * sizeof(uint64_t);

    unit->DomainIDs = kmalloc(bytes);
    if (unit->DomainIDs == NULL) {
        ERROR("__AllocateDomainIDs: allocating the bitmap of %u domain IDs at %llx failed",
              unit->DomainCount, unit->Description.RegisterBase);
        return OS_EOOM;
    }

    memset(unit->DomainIDs, 0, bytes);
    unit->DomainIDs[0] = 1ULL;
    return OS_EOK;
}

oserr_t
VTDUnitCreate(
    _In_    const VTDDescription_t* description,
    _InOut_ VTDUnit_t**             unitOut)
{
    VTDUnit_t*           unit;
    DMAIOMMUUnitConfig_t config;
    oserr_t              status;

    if (description == NULL || unitOut == NULL) {
        ERROR("VTDUnitCreate: missing description or output pointer");
        return OS_EINVALPARAMS;
    }

    if (*unitOut != NULL) {
        WARNING("VTDUnitCreate: output already contains a unit");
        return OS_EBUSY;
    }

    status = __CheckDescription(description);
    if (status != OS_EOK) {
        return status;
    }

    unit = kmalloc(sizeof(VTDUnit_t));
    if (unit == NULL) {
        ERROR("VTDUnitCreate: allocating unit at %llx failed", description->RegisterBase);
        return OS_EOOM;
    }

    memset(unit, 0, sizeof(VTDUnit_t));

    // Map the registers and read the capabilities without writing anything
    // or showing RAM to the unit.
    unit->Description = *description;
    status = DMAIOMMUUnitBaseInitialize(
        &unit->Base,
        description->RegisterBase,
        description->RegisterLength,
        X86MapDevice
    );
    if (status != OS_EOK) {
        kfree(unit);
        return status;
    }

    status = __ProbeHardware(unit);
    if (status != OS_EOK) {
        kfree(unit);
        return status;
    }

    status = __AllocateDomainIDs(unit);
    if (status != OS_EOK) {
        kfree(unit);
        return status;
    }

    VTDTableInitialize(unit);

    // Devices must never get a buffer in the interrupt range, because the unit
    // takes a write there as an interrupt message.
    config = (DMAIOMMUUnitConfig_t) {
        .Granularity = DMA_IOMMU_MEMORY_PAGE_SIZE,
        .AddressLimit = unit->AddressLimit,
        .PhysicalLimit = unit->PhysicalLimit,
        .CompletionTimeoutNs = DMA_IOMMU_WAIT_MAX_NS,
        .ReservedRangeCount = 1,
        .ReservedRanges = {
            { .First = VTD_INTERRUPT_RANGE_FIRST, .Last = VTD_INTERRUPT_RANGE_LAST }
        }
    };

    status = DMAIOMMUUnitCreate(
        &config,
        &g_operations,
        unit,
        &unit->Base.Backend
    );
    if (status != OS_EOK) {
        ERROR("VTDUnitCreate: creating the generic unit at %llx failed: %u", description->RegisterBase, status);
        kfree(unit->DomainIDs);
        kfree(unit);
        return status;
    }

    *unitOut = unit;
    TRACE("VTDUnitCreate: probed unit at %llx, %u table levels, %u domain IDs, %u fault records, %s walks",
          description->RegisterBase, unit->TableLevels, unit->DomainCount, unit->FaultRecordCount,
          unit->CoherentWalks ? "coherent" : "non-coherent");
    return OS_EOK;
}

// Logs one warning that says what a unit does with a list of functions until
// each of them is connected. count is at most VTD_MAX_PASS_THROUGH. The line then
// fits in one log message (OSKERNELLOG_MESSAGE_MAX).
static void
__WarnFunctions(
    _In_ VTDUnit_t*      unit,
    _In_ const char*     action,
    _In_ const uint16_t* requesterIDs,
    _In_ uint32_t        count)
{
    char text[VTD_MAX_PASS_THROUGH * __FUNCTION_TEXT_LENGTH + 1U];

    // A requester ID holds the bus in bits 15:8, the device in bits 7:3 and the
    // function in bits 2:0.
    text[0] = '\0';
    for (uint32_t index = 0; index < count; index++) {
        snprintf(
            &text[index * __FUNCTION_TEXT_LENGTH],
            __FUNCTION_TEXT_LENGTH + 1U,
            " %02x:%02x.%x",
            (unsigned int)requesterIDs[index] >> 8,
            ((unsigned int)requesterIDs[index] >> 3) & 0x1FU,
            (unsigned int)requesterIDs[index] & 0x7U
        );
    }

    WARNING("__WarnFunctions: VT-d unit at %llx, segment %u, %s until they are connected:%s",
            unit->Description.RegisterBase, unit->Description.Segment, action, &text[0]);
}

// Keeps the list for the start. Entered with the unit mutex held. No address
// space can exist before the start, so the domain ID of the pass through entries
// is still free here.
static oserr_t
__SetPassThroughLocked(
    _In_ VTDUnit_t*      unit,
    _In_ const uint16_t* requesterIDs,
    _In_ uint32_t        count)
{
    VTDPassThrough_t* list = &unit->PassThrough;

    if (atomic_load(&unit->Base.State) != DMAIOMMUUnitBaseProbed || list->Count != 0) {
        WARNING("__SetPassThroughLocked: the unit at %llx was started or already has a list",
                unit->Description.RegisterBase);
        return OS_EBUSY;
    }

    for (uint32_t index = 0; index < count; index++) {
        for (uint32_t previous = 0; previous < index; previous++) {
            if (requesterIDs[previous] == requesterIDs[index]) {
                ERROR("__SetPassThroughLocked: requester %x is listed twice at %llx",
                      (uint32_t)requesterIDs[index], unit->Description.RegisterBase);
                return OS_EINVALPARAMS;
            }
        }
    }

    if ((unit->ExtendedCapability & VTD_ECAP_PASS_THROUGH) == 0) {
        __WarnFunctions(unit, "can't pass through and refuses these functions", requesterIDs, count);
        return OS_ENOTSUPPORTED;
    }

    for (uint32_t index = 0; index < count; index++) {
        list->RequesterIDs[index] = requesterIDs[index];
        list->States[index] = VTDPassThroughListed;
    }
    list->Count = count;
    unit->DomainIDs[0] |= 1ULL << VTD_PASS_THROUGH_DOMAIN_ID;
    return OS_EOK;
}

oserr_t
VTDUnitSetPassThrough(
    _In_ VTDUnit_t*      unit,
    _In_ const uint16_t* requesterIDs,
    _In_ uint32_t        count)
{
    oserr_t status;

    if (unit == NULL || requesterIDs == NULL || count == 0 || count > VTD_MAX_PASS_THROUGH) {
        ERROR("VTDUnitSetPassThrough: missing unit or list, or invalid count %u", count);
        return OS_EINVALPARAMS;
    }

    DMAIOMMUUnitLock(unit->Base.Backend);
    status = __SetPassThroughLocked(unit, requesterIDs, count);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    return status;
}

// Waits until the global status bit of the last global command shows the
// value that command asked for. Checks the queue for errors on every pass,
// so an error is not hidden behind a status bit that did change.
static oserr_t
__WaitStatus(
    _In_ VTDUnit_t*                unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    for (;;) {
        status = VTDQueueCheck(unit);
        if (status != OS_EOK) {
            return status;
        }

        if ((__VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS) & unit->PendingStatusMask) ==
            unit->PendingStatusValue) {
            return OS_EOK;
        }

        if (DMAIOMMUDeadlineExpired(deadline)) {
            WARNING("__WaitStatus: timeout at %llx, status bit %x, expected %x",
                    unit->Description.RegisterBase, unit->PendingStatusMask, unit->PendingStatusValue);
            return OS_ETIMEOUT;
        }
    }
}

// Writes one command to the global command register. The VT-d specification
// asks software to build the value from the global status register: the bits
// that stay on (translation, queue, interrupt remapping and others) keep
// their state, and the one-shot bits are cleared so their action does not
// happen again. Then the one bit of this command is set or cleared. The
// status bit of a command is at the same position as its command bit, and is
// saved so __WaitStatus, or a teardown after a timeout, can wait for it.
static void
__IssueCommand(
    _In_ VTDUnit_t*       unit,
    _In_ uint32_t         bit,
    _In_ enum __VTDSwitch action)
{
    uint32_t command = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS) & ~VTD_GLOBAL_ONE_SHOT;

    if (action == __VTDSwitchOn) {
        command |= bit;
    } else {
        command &= ~bit;
    }

    unit->PendingStatusMask = bit;
    unit->PendingStatusValue = action == __VTDSwitchOn ? bit : 0;
    __VTDWrite32(unit->Base.Registers, VTD_GLOBAL_COMMAND, command);
}

// Writes one global command and waits for its status bit.
static oserr_t
__RunCommand(
    _In_ VTDUnit_t*                unit,
    _In_ uint32_t                  bit,
    _In_ enum __VTDSwitch          action,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    __IssueCommand(unit, bit, action);
    return __WaitStatus(unit, deadline);
}

// Refuses a unit that firmware left running. Writes nothing (D3).
// - Translation on: the devices behind it already depend on firmware tables.
// - Interrupt remapping on: firmware may have set up interrupts in the
//   remapped format, which break if it is turned off. Stage 5 has no
//   interrupt remapping (docs/iommu-patch-5a.md, C2).
// - Queue on: firmware turns it on only together with interrupt remapping.
static oserr_t
__CheckIdle(
    _In_ VTDUnit_t* unit)
{
    uint32_t globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);

    if ((globalStatus & VTD_GLOBAL_TRANSLATION) != 0) {
        ERROR("__CheckIdle: firmware left translation on at %llx", unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    if ((globalStatus & VTD_GLOBAL_REMAPPING) != 0) {
        ERROR("__CheckIdle: firmware left interrupt remapping on at %llx", unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    if ((globalStatus & VTD_GLOBAL_QUEUE) != 0) {
        ERROR("__CheckIdle: firmware left the invalidation queue on at %llx", unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Allocates one page of the pool for something the unit reads or writes.
static oserr_t
__AllocatePage(
    _In_  VTDUnit_t*             unit,
    _In_  const char*            name,
    _Out_ DMAIOMMUMemoryBlock_t* blockOut)
{
    oserr_t status;

    status = DMAIOMMUMemoryAllocate(
        &unit->Base.Memory,
        DMA_IOMMU_MEMORY_PAGE_SIZE,
        DMA_IOMMU_MEMORY_PAGE_SIZE,
        blockOut
    );
    if (status != OS_EOK) {
        ERROR("__AllocatePage: allocating the %s at %llx failed: %u", name, unit->Description.RegisterBase, status);
    }
    return status;
}

// Takes the table memory pool and the three pages the unit uses from the
// start: the root table, the queue and the queue status words. The pool
// zeroes every page, so the root table is empty.
static oserr_t
__AllocateControlMemory(
    _In_ VTDUnit_t* unit)
{
    oserr_t status;

    status = DMAIOMMUMemoryInitialize(
        &unit->Base.Memory,
        VTD_MEMORY_POOL_SIZE,
        unit->PhysicalLimit
    );
    if (status != OS_EOK) {
        ERROR("__AllocateControlMemory: allocating table memory at %llx failed: %u",
              unit->Description.RegisterBase, status);
        return status;
    }

    status = __AllocatePage(unit, "root table", &unit->RootTable);
    if (status != OS_EOK) {
        return status;
    }

    status = __AllocatePage(unit, "invalidation queue", &unit->Queue);
    if (status != OS_EOK) {
        return status;
    }
    return __AllocatePage(unit, "queue status words", &unit->QueueStatus);
}

// Masks the fault interrupt, frees every fault record and clears the fault
// status bits. Faults are polled later (D9), and old faults from firmware or
// an earlier kernel would look like new ones.
static void
__ClearFaults(
    _In_ VTDUnit_t* unit)
{
    unit->StartProgress = VTDFaultsCleared;
    __VTDWrite32(unit->Base.Registers, VTD_FAULT_CONTROL, VTD_FAULT_CONTROL_MASK);
    for (uint32_t i = 0; i < unit->FaultRecordCount; i++) {
        __VTDWrite32(
            unit->Base.Registers,
            unit->FaultRecordOffset + i * VTD_FAULT_RECORD_SIZE + VTD_FAULT_RECORD_FLAGS,
            VTD_FAULT_RECORD_FAULT
        );
    }
    __VTDWrite32(unit->Base.Registers, VTD_FAULT_STATUS, VTD_FAULT_STATUS_CLEAR);
}

// Gives the unit the queue page and turns the queue on. The tail is set to 0
// first. The unit starts reading at entry 0 when the queue is turned on. The
// queue address carries QS 0 (256 entries) and DW 0 (16-byte entries).
static oserr_t
__EnableQueue(
    _In_ VTDUnit_t*                unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    unit->StartProgress = VTDQueueEnableIssued;
    unit->QueueSubmitted = 0;
    unit->QueueCompleted = 0;
    __VTDWrite32(unit->Base.Registers, VTD_QUEUE_TAIL, 0);
    __VTDWrite64(unit->Base.Registers, VTD_QUEUE_ADDRESS, unit->Queue.PhysicalAddress);
    return __RunCommand(unit, VTD_GLOBAL_QUEUE, __VTDSwitchOn, deadline);
}

// Gives the unit the address of the root table. A unit whose walks are not
// coherent reads the table from memory, so the page is flushed out of the CPU
// caches first. The root table address carries translation table
// mode 0 (legacy mode) in bits 11:10.
static oserr_t
__SetRootTable(
    _In_ VTDUnit_t*                unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    if (!unit->CoherentWalks) {
        X86CacheFlushRange(unit->RootTable.VirtualAddress, unit->RootTable.Length);
    }

    unit->StartProgress = VTDRootPointerIssued;
    __VTDWrite64(unit->Base.Registers, VTD_ROOT_TABLE_ADDRESS, unit->RootTable.PhysicalAddress);
    return __RunCommand(unit, VTD_GLOBAL_ROOT_POINTER, __VTDSwitchOn, deadline);
}

// Runs the steps of D3 in their order. Each step waits for the unit before
// the next starts, because each depends on the one before:
// 1. Faults are cleared first, so faults recorded after the start are new.
// 2. The queue goes on before the root table is set, because the unit may
//    cache entries of the new root table at once, and only the queue can
//    drop them.
// 3. The root table is set before the global invalidations, so they drop
//    whatever the unit cached from firmware tables.
// 4. Translation goes on last, when the unit sees only the root table of the
//    kernel. It is empty apart from the pass through entries.
// StartProgress records each step, so teardown knows what to undo.
static oserr_t
__StartHardware(
    _In_ VTDUnit_t*                unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    __ClearFaults(unit);

    status = __EnableQueue(unit, deadline);
    if (status != OS_EOK) {
        return status;
    }

    status = __SetRootTable(unit, deadline);
    if (status != OS_EOK) {
        return status;
    }

    VTDQueueBatchPrepareGlobal(unit, &unit->StartupBatch);
    unit->StartProgress = VTDStartupInvalidation;
    status = VTDQueueBatchRun(unit, &unit->StartupBatch, deadline);
    if (status != OS_EOK) {
        return status;
    }

    unit->StartProgress = VTDTranslationEnableIssued;
    status = __RunCommand(unit, VTD_GLOBAL_TRANSLATION, __VTDSwitchOn, deadline);
    if (status != OS_EOK) {
        return status;
    }
    unit->StartProgress = VTDStartupComplete;
    return OS_EOK;
}

// Checks that firmware left the unit idle, takes the table memory, writes the
// pass through entries, and then brings the unit up within one 100 ms budget.
// The budget begins after the last allocation and covers the hardware waits
// only, as in the SMMU backends.
// Entered with the unit mutex held through DMAIOMMUUnitBaseStart.
static oserr_t
__StartLocked(
    _In_ void* context)
{
    VTDUnit_t*         unit = context;
    DMAIOMMUDeadline_t deadline;
    oserr_t            status;

    status = DMAIOMMUUnitCheck(unit->Base.Backend);
    if (status != OS_EOK) {
        return status;
    }

    status = __CheckIdle(unit);
    if (status != OS_EOK) {
        return status;
    }

    status = __AllocateControlMemory(unit);
    if (status != OS_EOK) {
        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {
            DMAIOMMUUnitBaseFail(&unit->Base, status);
        }
        return status;
    }

    // Logs why it fails. VTDUnitDestroy frees the tables then.
    status = VTDPassThroughWriteEntries(unit);
    if (status != OS_EOK) {
        return status;
    }

    // Nothing has been written to the unit yet. If the budget cannot begin,
    // the start fails and VTDUnitDestroy frees the memory without a register
    // write.
    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    status = __StartHardware(unit, &deadline);
    if (status != OS_EOK) {
        ERROR("__StartLocked: start at %llx failed at %s: %u",
              unit->Description.RegisterBase, g_startSteps[unit->StartProgress], status);
        return status;
    }

    status = DMAIOMMUUnitCheck(unit->Base.Backend);
    if (status != OS_EOK) {
        WARNING("__StartLocked: unit failed during start at %llx", unit->Description.RegisterBase);
        return status;
    }

    if (unit->PassThrough.Count != 0) {
        __WarnFunctions(
            unit,
            "passes these functions through",
            unit->PassThrough.RequesterIDs,
            unit->PassThrough.Count
        );
    }

    TRACE("__StartLocked: unit at %llx translates, %u table levels, address limit %llx",
          unit->Description.RegisterBase, unit->TableLevels, unit->AddressLimit);
    return OS_EOK;
}

oserr_t
VTDUnitStart(
    _In_ VTDUnit_t* unit)
{
    if (unit == NULL) {
        ERROR("VTDUnitStart: missing unit");
        return OS_EINVALPARAMS;
    }
    return DMAIOMMUUnitBaseStart(&unit->Base, __StartLocked, unit);
}

DMAIOMMUUnit_t*
VTDUnitGetBackend(
    _In_ VTDUnit_t* unit)
{
    return unit == NULL ? NULL : unit->Base.Backend;
}

// Does not use __IssueCommand and __WaitStatus. They keep the pending command
// in the unit's record and check the queue, and this call may do neither (see
// vtd.h). The command value is built from the status register, so everything
// else that is on stays on. The one-shot bits are cleared, because writing them
// back would repeat their action.
oserr_t
VTDUnitStop(
    _In_ VTDUnit_t* unit)
{
    DMAIOMMUDeadline_t deadline;
    uint32_t           globalStatus;
    oserr_t            status;

    if (unit == NULL) {
        ERROR("VTDUnitStop: missing unit");
        return OS_EINVALPARAMS;
    }

    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);
    if ((globalStatus & VTD_GLOBAL_TRANSLATION) == 0) {
        return OS_EOK;
    }

    // The write comes before the clock is needed, so the unit gets the command
    // even if the wait can't begin.
    __VTDWrite32(
        unit->Base.Registers,
        VTD_GLOBAL_COMMAND,
        globalStatus & ~(VTD_GLOBAL_ONE_SHOT | VTD_GLOBAL_TRANSLATION)
    );

    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    while ((__VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS) & VTD_GLOBAL_TRANSLATION) != 0) {
        if (DMAIOMMUDeadlineExpired(&deadline)) {
            return OS_ETIMEOUT;
        }
    }

    DEBUG("VTDUnitStop: unit at %llx no longer translates", unit->Description.RegisterBase);
    return OS_EOK;
}

// Turns translation off, after the start's last global command has taken
// effect. A unit whose start never wrote the queue address has no pointer to
// pool memory and needs nothing more. Clearing faults wrote no address.
static oserr_t
__StopTranslation(
    _In_ VTDUnit_t*                unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    if (unit->CloseProgress == VTDCloseInitial) {
        // A global command of the start may still be on its way. Wait for it
        // before the global command register is written again.
        if (unit->PendingStatusMask != 0) {
            status = __WaitStatus(unit, deadline);
            if (status != OS_EOK) {
                return status;
            }
        }

        if (unit->StartProgress < VTDQueueEnableIssued) {
            unit->CloseProgress = VTDCloseHardwareStopped;
            return OS_EOK;
        }

        if (unit->StartProgress < VTDTranslationEnableIssued) {
            unit->CloseProgress = VTDCloseInvalidation;
            VTDQueueBatchPrepareGlobal(unit, &unit->ShutdownBatch);
            return OS_EOK;
        }

        unit->CloseProgress = VTDCloseTranslationIssued;
        __IssueCommand(unit, VTD_GLOBAL_TRANSLATION, __VTDSwitchOff);
    }

    if (unit->CloseProgress == VTDCloseTranslationIssued) {
        status = __WaitStatus(unit, deadline);
        if (status != OS_EOK) {
            return status;
        }
        unit->CloseProgress = VTDCloseInvalidation;
        VTDQueueBatchPrepareGlobal(unit, &unit->ShutdownBatch);
    }
    return OS_EOK;
}

// Stops the unit in steps that can go on after a timeout:
// 1. Translation off, so DMA no longer uses the tables.
// 2. A last batch through the queue. Its wait entry is done only after every
//    entry before it, including a start batch that timed out, so the unit no
//    longer reads the queue or writes status words afterwards.
// 3. Queue off.
// CloseProgress records each step.
static oserr_t
__StopHardware(
    _In_ VTDUnit_t*                unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    if (unit->CloseProgress <= VTDCloseTranslationIssued) {
        status = __StopTranslation(unit, deadline);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (unit->CloseProgress == VTDCloseInvalidation) {
        status = VTDQueueBatchRun(unit, &unit->ShutdownBatch, deadline);
        if (status != OS_EOK) {
            return status;
        }

        unit->CloseProgress = VTDCloseQueueIssued;
        __IssueCommand(unit, VTD_GLOBAL_QUEUE, __VTDSwitchOff);
    }

    if (unit->CloseProgress == VTDCloseQueueIssued) {
        status = __WaitStatus(unit, deadline);
        if (status != OS_EOK) {
            return status;
        }
        unit->CloseProgress = VTDCloseHardwareStopped;
    }
    return OS_EOK;
}

// Returns one page to the pool. A page that was never allocated has length 0.
static oserr_t
__FreePage(
    _In_ VTDUnit_t*             unit,
    _In_ DMAIOMMUMemoryBlock_t* block)
{
    oserr_t status;

    if (block->Length == 0) {
        return OS_EOK;
    }

    status = DMAIOMMUMemoryFree(&unit->Base.Memory, block);
    if (status != OS_EOK) {
        ERROR("__FreePage: freeing the page at %llx failed: %u", (uint64_t)block->PhysicalAddress, status);
        DMAIOMMUUnitBaseFail(&unit->Base, status);
    }
    return status;
}

// Returns the context table pages, the other pages and the pool. The unit
// must be stopped, so it no longer reads or writes them. Context tables stay
// allocated, and linked into the root table, from the first connect on a bus
// until here (D8). Those of the pass through list are linked from the start on.
// A page that was freed before a retry of this call has length 0 and is skipped.
static oserr_t
__FreeControlMemory(
    _In_ VTDUnit_t* unit)
{
    oserr_t status;

    for (uint32_t bus = 0; bus < VTD_BUS_COUNT; bus++) {
        status = __FreePage(unit, &unit->ContextTables[bus].Block);
        if (status != OS_EOK) {
            return status;
        }
        unit->ContextTables[bus].State = VTDContextTableMissing;
    }

    status = __FreePage(unit, &unit->RootTable);
    if (status != OS_EOK) {
        return status;
    }

    status = __FreePage(unit, &unit->Queue);
    if (status != OS_EOK) {
        return status;
    }

    status = __FreePage(unit, &unit->QueueStatus);
    if (status != OS_EOK) {
        return status;
    }

    status = DMAIOMMUMemoryDestroy(&unit->Base.Memory);
    if (status != OS_EOK) {
        ERROR("__FreeControlMemory: releasing table memory at %llx failed: %u",
              unit->Description.RegisterBase, status);
        return status;
    }
    return OS_EOK;
}

// Stops the unit if the start wrote any register, then frees the pool.
// Entered with the unit mutex held through DMAIOMMUUnitBaseDestroy. After a
// timeout, the next call goes on from the saved CloseProgress.
static oserr_t
__ShutdownLocked(
    _In_ void* context)
{
    VTDUnit_t*         unit = context;
    DMAIOMMUDeadline_t deadline;
    oserr_t            status;

    if (unit->StartProgress != VTDNoWrites && unit->CloseProgress != VTDCloseHardwareStopped) {
        status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);
        if (status != OS_EOK) {
            return status;
        }

        status = __StopHardware(unit, &deadline);
        if (status != OS_EOK) {
            ERROR("__ShutdownLocked: stopping the unit at %llx failed at %s: %u",
                  unit->Description.RegisterBase, g_closeSteps[unit->CloseProgress], status);
            return status;
        }
    }
    return __FreeControlMemory(unit);
}

oserr_t
VTDUnitDestroy(
    _InOut_ VTDUnit_t** unit)
{
    VTDUnit_t* instance;
    oserr_t    status;

    if (unit == NULL || *unit == NULL) {
        return OS_EOK;
    }

    instance = *unit;

    status = DMAIOMMUUnitBaseDestroy(&instance->Base, __ShutdownLocked, instance);
    if (status != OS_EOK) {
        return status;
    }

    // The domain ID bitmap is software state only. It goes after the unit is
    // stopped and the generic unit is destroyed.
    kfree(instance->DomainIDs);
    kfree(instance);
    *unit = NULL;
    return OS_EOK;
}
