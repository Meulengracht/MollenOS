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
 * MMU-500 probing, startup, and shutdown.
 * No production boot caller starts this backend yet. Callers must supply
 * powered, safe MMIO access and exclusive control of the Non-secure register
 * banks and stream match slots before starting a unit.
 */

#include "private.h"
#include <arm64/memory.h>
#include <debug.h>
#include <heap.h>
#include <limits.h>
#include <string.h>

// Generic DMA IOMMU operations registered for each MMU-500 unit.
static const DMAIOMMUBackendOps_t g_operations = {
    .CreateSpace = SMMU500SpaceCreate,
    .DestroySpace = SMMU500SpaceDestroy,
    .PrepareMapping = SMMU500MappingPrepare,
    .InstallMapping = SMMU500MappingInstall,
    .RemoveMapping = SMMU500MappingRemove,
    .DestroyMapping = SMMU500MappingDestroy,
    .PrepareHardwareIDs = SMMU500HardwareIDsPrepare,
    .ConnectHardwareIDs = SMMU500HardwareIDsConnect,
    .DisconnectHardwareIDs = SMMU500HardwareIDsDisconnect,
    .DestroyHardwareIDs = SMMU500HardwareIDsDestroy
};

// Check the IDR7 revision byte (major in high nibble, minor in low nibble)
// against the tested MMU-500 r0p0 through r2p4 hardware revisions.
static bool
__IsSupportedRevision(
    _In_ uint32_t revision)
{
    static const uint32_t supported[] = { 0x00U, 0x10U, 0x20U, 0x21U, 0x22U, 0x24U };

    for (size_t index = 0; index < SIZEOF_ARRAY(supported); index++) {
        if (supported[index] == revision) {
            return true;
        }
    }
    return false;
}

// Verify that this MMU-500 supports every feature the driver relies on:
// stage-2 translation, stream matching, 4 KiB pages, standard 15-bit IDs,
// valid 32..48-bit address encodings, and a known revision. Logs the specific
// missing capability on rejection.
static oserr_t
__CheckCapabilities(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       idr0,
    _In_ uint32_t       idr2)
{
    uint32_t required = SMMU500_IDR0_STAGE2 | SMMU500_IDR0_MATCHING;
    uint32_t input = idr2 & 15U;  // IDR2.IAS [3:0]: device input address width index.
    uint32_t output = (idr2 >> 4) & 15U; // IDR2.OAS [7:4]: physical output address width index.

    if ((idr0 & required) != required) {
        ERROR("__CheckCapabilities: stage-2 translation and stream matching are required at %llx",
              unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    if ((idr0 & SMMU500_IDR0_EXVMIDS) != 0) {
        ERROR("__CheckCapabilities: extended VMIDs are not supported at %llx",
              unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    if ((idr2 & SMMU500_IDR2_GRANULE4K) == 0) {
        ERROR("__CheckCapabilities: 4 KiB pages are not supported at %llx", unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    // Encodings 0..5 correspond to 32, 36, 40, 42, 44, and 48 bits.
    if (input >= 6U || output >= 6U) {
        ERROR("__CheckCapabilities: unknown address size, input %u, output %u at %llx",
              input, output, unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    if (!__IsSupportedRevision(unit->Revision)) {
        ERROR("__CheckCapabilities: unsupported revision %x at %llx",
              unit->Revision, unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    // Record silicon revision errata workarounds applied during startup and
    // context bank programming.
    unit->Errata = SMMU500_ERRATUM_TLBI_BARRIER;
    if (unit->Revision >= 0x20U) {
        unit->Errata |= SMMU500_ERRATUM_CACHE_LOCK;
    }
    if (unit->Revision <= 0x24U) {
        unit->Errata |= SMMU500_ERRATUM_DISABLE_CPRE;
    }

    if ((idr0 & SMMU500_IDR0_CTTW) == 0) {
        // CTTW is an SoC tie-off pin that can be miswired. Firmware tables are
        // the source of truth for table coherency, so warn without changing
        // transaction attributes or failing the probe.
        WARNING("__CheckCapabilities: firmware specifies coherent walks with CTTW clear at %llx",
                unit->Description.RegisterBase);
    }
    return OS_EOK;
}

// Decode register page size, context bank offsets, resource counts, Stream ID
// mask, and address widths from IDR0..IDR2. Reject units whose resource counts
// exceed SMMU500_MAX_RESOURCES or whose register window is too small or unaligned.
static oserr_t
__ReadHardwareLayout(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       idr0,
    _In_ uint32_t       idr1,
    _In_ uint32_t       idr2)
{
    static const uint32_t addressBits[] = { 32, 36, 40, 42, 44, 48 };
    uint32_t              sidBits = (idr0 >> 9) & 15U;    // IDR0.NUMSIDB [12:9]: Stream ID bit width.
    uint32_t              input = idr2 & 15U;             // IDR2.IAS [3:0].
    uint32_t              output = (idr2 >> 4) & 15U;     // IDR2.OAS [7:4].
    uint32_t              pageIndex = (idr1 >> 28) & 7U;  // IDR1.NUMPAGENDXB [30:28]: global space pages = 2^(pageIndex+1).
    uint32_t              limit;

    // IDR1 bit 31 (PAGESIZE) selects 64 KiB register pages (shift 16) vs 4 KiB (shift 12).
    unit->PageShift = (idr1 & (1U << 31)) != 0 ? 16U : 12U;
    unit->ContextBase = 1U << (unit->PageShift + pageIndex + 1U);
    unit->ContextCount = idr1 & 255U;          // IDR1.NUMCB [7:0].
    unit->Stage2Count = (idr1 >> 16) & 255U;   // IDR1.NUMS2CB [23:16].
    unit->HardwareSlotCount = idr0 & 255U;     // IDR0.NUMSMRG [7:0].
    unit->SlotCount = unit->HardwareSlotCount;

    // NUMS2CB counts dedicated stage-2 banks. When zero, all general context
    // banks still support stage 2. Dedicated banks sit at the lowest indices
    // and are picked first by __FindFreeContextBank.
    if (unit->ContextCount == 0 || unit->ContextCount > SMMU500_MAX_RESOURCES ||
        unit->Stage2Count > unit->ContextCount || unit->HardwareSlotCount == 0) {
        ERROR("__ReadHardwareLayout: unsupported counts at %llx: %u context banks, "
              "%u dedicated stage-2 banks, %u stream slots",
              unit->Description.RegisterBase, unit->ContextCount, unit->Stage2Count, unit->HardwareSlotCount);
        return OS_ENOTSUPPORTED;
    }

    // Qualcomm hypervisors may expose >128 stream match slots without trapping
    // slots above 127 reliably. Clamp SlotCount to the architected 128 slots.
    if (unit->SlotCount > SMMU500_MAX_RESOURCES) {
        unit->SlotCount = SMMU500_MAX_RESOURCES;
        unit->Errata |= SMMU500_ERRATUM_SMRG_LIMIT_128;
        WARNING("__ReadHardwareLayout: clamping %u stream slots to %u at %llx",
                unit->HardwareSlotCount, unit->SlotCount, unit->Description.RegisterBase);
    }

    // Ensure the firmware MMIO length covers both the global region (ContextBase
    // bytes) and all context bank pages (another ContextBase bytes).
    if (unit->ContextCount > (1U << (pageIndex + 1U)) ||
        (unit->Description.RegisterBase & ((1ULL << unit->PageShift) - 1ULL)) != 0 ||
        unit->Description.RegisterLength < 2ULL * unit->ContextBase) {
        ERROR("__ReadHardwareLayout: invalid register window at %llx, length %llx: "
              "%u context banks, bank base %x, page shift %u",
              unit->Description.RegisterBase, unit->Description.RegisterLength,
              unit->ContextCount, unit->ContextBase, unit->PageShift);
        return OS_ENOTSUPPORTED;
    }

    unit->SIDBits = sidBits;
    if ((idr0 & SMMU500_IDR0_EXIDS) != 0) {
        unit->StreamIdFormat = SMMU500StreamIdExtended;
        unit->SIDMask = SMMU500_SMR_EXID_ID_MASK;
    } else {
        if (sidBits == 0) {
            ERROR("__ReadHardwareLayout: zero SID width at %llx", unit->Description.RegisterBase);
            return OS_ENOTSUPPORTED;
        }
        unit->StreamIdFormat = SMMU500StreamIdStandard;
        unit->SIDMask = (1U << sidBits) - 1U;
    }
    unit->InputBits = addressBits[input];
    unit->OutputEncoding = output;

    // A level 0 start is not allowed with 40 or 42 output bits. Device
    // addresses are then kept as wide as the output addresses, so a unit with
    // 48 input and 40 output bits translates 40-bit device addresses.
    limit = ArmSMMUStage2InputBitsLimit(addressBits[output]);
    if (unit->InputBits > limit) {
        TRACE("__ReadHardwareLayout: using %u of %u input address bits at %llx, the output size is %u bits",
              limit, unit->InputBits, unit->Description.RegisterBase, addressBits[output]);
        unit->InputBits = limit;
    }

    unit->Stage2.AddressLimit = (1ULL << unit->InputBits) - 1ULL;
    unit->Stage2.PhysicalLimit = (1ULL << addressBits[output]) - 1ULL;

    // ArmSMMUStage2FormatGet picks the walk the architecture allows: 3 levels
    // from level 1 up to 39 bits, 3 levels from level 1 with a root of 2 or 8
    // joined pages for 40 or 42 bits when the output size is 40 or 42 bits,
    // and otherwise 4 levels from level 0.
    unit->Stage2.Format = ArmSMMUStage2FormatGet(unit->InputBits, addressBits[output]);
    if (unit->Stage2.Format == NULL) {
        ERROR("__ReadHardwareLayout: no stage 2 table format for %u input and %u output bits at %llx",
              unit->InputBits, addressBits[output], unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Read hardware ID registers without writing anything to the controller.
static oserr_t
__Probe(
    _In_ SMMU500Unit_t* unit)
{
    uint32_t idr0 = __SMMU500Read32(unit->Base.Registers, SMMU500_IDR0);
    uint32_t idr1 = __SMMU500Read32(unit->Base.Registers, SMMU500_IDR1);
    uint32_t idr2 = __SMMU500Read32(unit->Base.Registers, SMMU500_IDR2);
    uint32_t idr7 = __SMMU500Read32(unit->Base.Registers, SMMU500_IDR7);
    oserr_t  status;

    TRACE("__Probe: unit %llx, IDR0 %x, IDR1 %x, IDR2 %x, IDR7 %x",
          unit->Description.RegisterBase, idr0, idr1, idr2, idr7);
    unit->Revision = idr7 & 0xFFU;

    status = __CheckCapabilities(unit, idr0, idr2);
    if (status != OS_EOK) {
        return status;
    }
    return __ReadHardwareLayout(unit, idr0, idr1, idr2);
}

// Verify the firmware description before mapping registers: must describe an
// MMU-500 with cache-coherent table walks and a 4 KiB-aligned, non-wrapping
// MMIO window of at least one 4 KiB page.
static bool
__IsSupportedDescription(
    _In_ const ArmSMMUDescription_t* description)
{
    return description->Kind == ArmSMMU500 && description->TableCoherent &&
           description->RegisterLength >= 4096U && (description->RegisterLength & 4095U) == 0 &&
           (description->RegisterBase & 4095U) == 0 &&
           description->RegisterBase <= UINT64_MAX - (description->RegisterLength - 1U);
}

// Allocate zeroed tracking arrays for context banks and stream match slots.
static oserr_t
__AllocateRecords(
    _In_ SMMU500Unit_t* unit)
{
    unit->Contexts = kmalloc(unit->ContextCount * sizeof(*unit->Contexts));
    if (unit->Contexts == NULL) {
        ERROR("__AllocateRecords: allocating %u context bank records at %llx failed",
              unit->ContextCount, unit->Description.RegisterBase);
        return OS_EOOM;
    }

    memset(unit->Contexts, 0, unit->ContextCount * sizeof(*unit->Contexts));
    
    unit->Slots = kmalloc(unit->SlotCount * sizeof(*unit->Slots));
    if (unit->Slots == NULL) {
        ERROR("__AllocateRecords: allocating %u stream slot records at %llx failed",
              unit->SlotCount, unit->Description.RegisterBase);
        kfree(unit->Contexts);
        unit->Contexts = NULL;
        return OS_EOOM;
    }

    memset(unit->Slots, 0, unit->SlotCount * sizeof(*unit->Slots));
    return OS_EOK;
}

oserr_t
SMMU500UnitCreate(
    _In_    const ArmSMMUDescription_t* description,
    _InOut_ SMMU500Unit_t**             unitOut)
{
    SMMU500Unit_t*       unit;
    DMAIOMMUUnitConfig_t config;
    oserr_t              status;

    if (description == NULL || unitOut == NULL) {
        WARNING("SMMU500UnitCreate: missing description or output");
        return OS_EINVALPARAMS;
    }

    if (*unitOut != NULL) {
        WARNING("SMMU500UnitCreate: output already contains a unit");
        return OS_EBUSY;
    }

    if (!__IsSupportedDescription(description)) {
        ERROR("SMMU500UnitCreate: unsupported unit description, kind %u, register window %llx, length %llx",
              (uint32_t)description->Kind, description->RegisterBase, description->RegisterLength);
        return OS_ENOTSUPPORTED;
    }

    unit = kmalloc(sizeof(SMMU500Unit_t));
    if (unit == NULL) {
        ERROR("SMMU500UnitCreate: allocating unit at %llx failed", description->RegisterBase);
        return OS_EOOM;
    }

    memset(unit, 0, sizeof(SMMU500Unit_t));
    SpinlockConstruct(&unit->FaultLock);
    // Reserve VMID 0 so zeroed hardware entries never match a live space.
    unit->UsedVMIDs[0] = 1ULL;
    unit->StartMode = SMMU500StartResetAll;

    // Map MMIO registers and connect shared stage-2 hooks before probing.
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

    SMMU500Stage2Initialize(unit);

    status = __Probe(unit);
    if (status != OS_EOK) {
        kfree(unit);
        return status;
    }

    status = __AllocateRecords(unit);
    if (status != OS_EOK) {
        kfree(unit);
        return status;
    }

    // An SMMU has no device addresses that it leaves untranslated, so the
    // reserved ranges stay empty.
    config = (DMAIOMMUUnitConfig_t) {
        .Granularity = DMA_IOMMU_MEMORY_PAGE_SIZE,
        .AddressLimit = unit->Stage2.AddressLimit,
        .PhysicalLimit = unit->Stage2.PhysicalLimit,
        .CompletionTimeoutNs = DMA_IOMMU_WAIT_MAX_NS
    };
    
    status = DMAIOMMUUnitCreate(
        &config,
        &g_operations,
        unit,
        &unit->Base.Backend
    );
    if (status != OS_EOK) {
        ERROR("SMMU500UnitCreate: creating generic unit failed: %u", status);
        kfree(unit->Slots);
        kfree(unit->Contexts);
        kfree(unit);
        return status;
    }

    TRACE("SMMU500UnitCreate: unit %llx has %u context banks, %u stream slots, SID mask %x",
          description->RegisterBase, unit->ContextCount, unit->SlotCount, unit->SIDMask);
    *unitOut = unit;
    return OS_EOK;
}

oserr_t
SMMU500UnitSetStartMode(
    _In_ SMMU500Unit_t*        unit,
    _In_ enum SMMU500StartMode mode)
{
    if (unit == NULL || (mode != SMMU500StartResetAll && mode != SMMU500StartPreserveFirmware)) {
        return OS_EINVALPARAMS;
    }

    DMAIOMMUUnitLock(unit->Base.Backend);
    if (atomic_load(&unit->Base.State) != DMAIOMMUUnitBaseProbed) {
        DMAIOMMUUnitUnlock(unit->Base.Backend);
        return OS_EBUSY;
    }
    unit->StartMode = mode;
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    return OS_EOK;
}

oserr_t
SMMU500UnitConfigureInterrupts(
    _In_     SMMU500Unit_t*       unit,
    _In_Opt_ SMMU500FaultNotifyFn notify,
    _In_Opt_ void*                context)
{
    if (unit == NULL) {
        return OS_EINVALPARAMS;
    }

    DMAIOMMUUnitLock(unit->Base.Backend);
    if (atomic_load(&unit->Base.State) != DMAIOMMUUnitBaseProbed) {
        DMAIOMMUUnitUnlock(unit->Base.Backend);
        return OS_EBUSY;
    }
    unit->FaultNotify = notify;
    unit->FaultNotifyContext = context;
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    return OS_EOK;
}

bool
SMMU500UnitUsesInterrupts(
    _In_ SMMU500Unit_t* unit)
{
    return unit != NULL && unit->InterruptMode == SMMU500InterruptsActive;
}

// Configure CR0 for reset-all startup: unmatched streams fault, global faults
// are recorded (plus GFIE/GCFGFIE when registered), EXIDENABLE matches the
// probed Stream ID format, and each context bank keeps private VMIDs.
static oserr_t
__WriteFaultingControls(
    _In_ SMMU500Unit_t* unit)
{
    uint32_t control = __SMMU500Read32(unit->Base.Registers, SMMU500_CR0);

    control = (control & ~SMMU500_CR0_FIELDS) | SMMU500_CR0_FAULTS |
              SMMU500_CR0_UNMATCHED_FAULT | SMMU500_CR0_PRIVATE_VMID |
              unit->GlobalIrqBits;
    if (unit->StreamIdFormat == SMMU500StreamIdExtended) {
        control |= SMMU500_CR0_EXIDENABLE;
    }
    return SMMU500WriteChecked(unit, SMMU500_CR0, control, SMMU500_CR0_FIELDS);
}

// Configure CR0 in preserve-firmware mode: keep firmware EXIDENABLE, USFCFG,
// BSU, and other bits intact while clearing CLIENTPD and enabling global fault
// recording and any registered global fault interrupts.
static oserr_t
__WritePreservedControls(
    _In_ SMMU500Unit_t* unit)
{
    uint32_t mask = SMMU500_CR0_CLIENTPD | SMMU500_CR0_FAULTS | unit->GlobalIrqBits;
    uint32_t control = __SMMU500Read32(unit->Base.Registers, SMMU500_CR0);

    control = (control & ~SMMU500_CR0_CLIENTPD) | SMMU500_CR0_FAULTS | unit->GlobalIrqBits;
    return SMMU500WriteChecked(unit, SMMU500_CR0, control, mask);
}

// Clear MMU-500 cache bypass bits in ACR so table walks and TLBs cache
// normally. Hardware from r2p0 onward also has a cache lock bit to clear.
// In preserve-firmware mode, log a warning if Secure world locked ACR instead
// of failing the unit.
static oserr_t
__ClearCacheControls(
    _In_ SMMU500Unit_t* unit)
{
    uint32_t mask = SMMU500_ACR_BYPASS_CACHE;
    uint32_t control;
    uint32_t desired;

    if ((unit->Errata & SMMU500_ERRATUM_CACHE_LOCK) != 0) {
        mask |= SMMU500_ACR_CACHE_LOCK;
    }
    control = __SMMU500Read32(unit->Base.Registers, SMMU500_ACR);
    desired = control & ~mask;

    if (unit->StartMode == SMMU500StartPreserveFirmware) {
        uint32_t observed;

        __SMMU500Write32(unit->Base.Registers, SMMU500_ACR, desired);
        __SMMU500Barrier();
        observed = __SMMU500Read32(unit->Base.Registers, SMMU500_ACR);
        if ((observed & mask) != (desired & mask)) {
            WARNING("__ClearCacheControls: ACR at %llx kept locked bits (expected %x, mask %x, read %x)",
                    unit->Description.RegisterBase, desired, mask, observed);
        }
        return SMMU500FaultCheck(unit);
    }
    return SMMU500WriteChecked(unit, SMMU500_ACR, desired, mask);
}

// Inspect firmware-configured SMR/S2CR slots and context banks before touching
// any register. Reconciles StreamIdFormat with firmware's sCR0.EXIDENABLE,
// marks active slots and banks as firmware-owned, records firmware VMIDs to
// prevent collisions, and classifies each firmware slot as untranslated or
// translating.
static oserr_t
__ScanFirmwareState(
    _In_ SMMU500Unit_t* unit)
{
    uint32_t page1 = __SMMU500GlobalPage1Offset(unit);
    uint32_t control = __SMMU500Read32(unit->Base.Registers, SMMU500_CR0);
    uint32_t idr0 = __SMMU500Read32(unit->Base.Registers, SMMU500_IDR0);
    uint32_t firmwareSlots = 0;
    uint32_t firmwareBanks = 0;

    if ((control & SMMU500_CR0_EXIDENABLE) != 0) {
        if ((idr0 & SMMU500_IDR0_EXIDS) == 0) {
            ERROR("__ScanFirmwareState: EXIDENABLE set without IDR0.EXIDS at %llx",
                  unit->Description.RegisterBase);
            return OS_ENOTSUPPORTED;
        }
        unit->StreamIdFormat = SMMU500StreamIdExtended;
        unit->SIDMask = SMMU500_SMR_EXID_ID_MASK;
    } else {
        if (unit->SIDBits == 0) {
            ERROR("__ScanFirmwareState: standard SID mode with zero SID width at %llx",
                  unit->Description.RegisterBase);
            return OS_ENOTSUPPORTED;
        }
        unit->StreamIdFormat = SMMU500StreamIdStandard;
        unit->SIDMask = (1U << unit->SIDBits) - 1U;
    }

    unit->TestSlot = UINT32_MAX;
    for (uint32_t slot = 0; slot < unit->SlotCount; slot++) {
        SMMU500StreamSlot_t* record = &unit->Slots[slot];
        uint32_t             smr = __SMMU500Read32(unit->Base.Registers, SMMU500_SMR(slot));
        uint32_t             s2cr = __SMMU500Read32(unit->Base.Registers, SMMU500_S2CR(slot));
        bool                 valid;

        memset(record, 0, sizeof(*record));
        valid = unit->StreamIdFormat == SMMU500StreamIdExtended
            ? (s2cr & SMMU500_S2CR_EXIDVALID) != 0
            : (smr & SMMU500_SMR_VALID) != 0;

        if (!valid) {
            record->State = SMMU500SlotFree;
            if (unit->TestSlot == UINT32_MAX) {
                unit->TestSlot = slot;
            }
            continue;
        }

        record->State = SMMU500SlotFirmware;
        record->FirmwareSMR = smr;
        record->FirmwareS2CR = s2cr;
        if (unit->StreamIdFormat == SMMU500StreamIdExtended) {
            record->FirmwareSID = smr & SMMU500_SMR_EXID_ID_MASK;
            record->FirmwareMask = (smr >> SMMU500_SMR_MASK_SHIFT) & SMMU500_SMR_EXID_ID_MASK;
        } else {
            record->FirmwareSID = smr & SMMU500_SMR_ID_MASK;
            record->FirmwareMask = (smr >> SMMU500_SMR_MASK_SHIFT) & SMMU500_SMR_ID_MASK;
        }

        if ((s2cr & SMMU500_S2CR_TYPE_MASK) == SMMU500_S2CR_TYPE_TRANSLATE) {
            uint32_t bank = s2cr & SMMU500_S2CR_BANK_MASK;

            if (bank < unit->ContextCount) {
                unit->Contexts[bank].State = SMMU500ContextBankFirmware;
            }
        }
        firmwareSlots++;
    }

    for (uint32_t bank = 0; bank < unit->ContextCount; bank++) {
        uint32_t bankOffset = __SMMU500ContextBankOffset(unit, bank);
        uint32_t sctlr = __SMMU500Read32(unit->Base.Registers, bankOffset + SMMU500_CB_SCTLR);
        uint32_t cbar;
        uint32_t vmid;

        if (unit->Contexts[bank].State != SMMU500ContextBankFirmware &&
            (sctlr & SMMU500_SCTLR_ENABLE) != 0) {
            unit->Contexts[bank].State = SMMU500ContextBankFirmware;
        }

        if (unit->Contexts[bank].State != SMMU500ContextBankFirmware) {
            continue;
        }

        cbar = __SMMU500Read32(unit->Base.Registers, page1 + SMMU500_CBAR(bank));
        vmid = cbar & SMMU500_CBAR_VMID_MASK;
        unit->Contexts[bank].FirmwareVMID = vmid;
        if (vmid != 0 && vmid < SMMU500_VMID_COUNT) {
            unit->UsedVMIDs[vmid >> 6] |= 1ULL << (vmid & 63U);
        }
        firmwareBanks++;
    }

    for (uint32_t slot = 0; slot < unit->SlotCount; slot++) {
        SMMU500StreamSlot_t* record = &unit->Slots[slot];
        uint32_t             type;
        uint32_t             bank;
        uint32_t             cbar;
        uint32_t             sctlr;

        if (record->State != SMMU500SlotFirmware) {
            continue;
        }

        type = record->FirmwareS2CR & SMMU500_S2CR_TYPE_MASK;
        if (type != SMMU500_S2CR_TYPE_TRANSLATE) {
            record->FirmwareKind = SMMU500FirmwareSlotUntranslated;
            continue;
        }

        bank = record->FirmwareS2CR & SMMU500_S2CR_BANK_MASK;
        if (bank >= unit->ContextCount) {
            record->FirmwareKind = SMMU500FirmwareSlotTranslating;
            continue;
        }

        cbar = __SMMU500Read32(unit->Base.Registers, page1 + SMMU500_CBAR(bank));
        sctlr = __SMMU500Read32(unit->Base.Registers,
                                __SMMU500ContextBankOffset(unit, bank) + SMMU500_CB_SCTLR);
        if ((sctlr & SMMU500_SCTLR_ENABLE) != 0 ||
            (cbar & SMMU500_CBAR_TYPE_MASK) == SMMU500_CBAR_TYPE_S1_S2_FAULT) {
            record->FirmwareKind = SMMU500FirmwareSlotTranslating;
        } else {
            record->FirmwareKind = SMMU500FirmwareSlotUntranslated;
        }
    }

    (void)firmwareSlots;
    (void)firmwareBanks;
    DEBUG("__ScanFirmwareState: unit %llx preserving %u firmware slots and %u firmware banks (format %u)",
          unit->Description.RegisterBase, firmwareSlots, firmwareBanks, (uint32_t)unit->StreamIdFormat);
    return OS_EOK;
}

// Put unused hardware stream slots into fault mode and clear their match masks.
// In preserve-firmware mode, firmware slots stay untouched.
static oserr_t
__ResetSlots(
    _In_ SMMU500Unit_t*            unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    for (uint32_t index = 0; index < unit->SlotCount; index++) {
        oserr_t status;

        if (unit->StartMode == SMMU500StartPreserveFirmware &&
            unit->Slots[index].State == SMMU500SlotFirmware) {
            continue;
        }

        if (DMAIOMMUDeadlineExpired(deadline)) {
            WARNING("__ResetSlots: unit %llx timed out at slot %u of %u",
                    unit->Description.RegisterBase, index, unit->SlotCount);
            return OS_ETIMEOUT;
        }

        status = SMMU500SlotSetFault(unit, index);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

// Test that TestSlot accepts every bit in SIDMask while inactive and its S2CR
// is already set to fault. Any SID bit that hardware drops cannot be matched
// safely later. Restore the slot SMR to 0 afterward.
static oserr_t
__CheckSIDBits(
    _In_ SMMU500Unit_t* unit)
{
    uint32_t smrMask = unit->StreamIdFormat == SMMU500StreamIdExtended
        ? SMMU500_SMR_EXID_FIELDS
        : SMMU500_SMR_FIELDS;
    uint32_t readBack;

    if (unit->TestSlot == UINT32_MAX) {
        WARNING("__CheckSIDBits: no free slot available at %llx, skipping SID width test",
                unit->Description.RegisterBase);
        return OS_EOK;
    }

    __SMMU500Write32(unit->Base.Registers, SMMU500_SMR(unit->TestSlot), unit->SIDMask);
    __SMMU500Barrier();

    readBack = __SMMU500Read32(unit->Base.Registers, SMMU500_SMR(unit->TestSlot));
    if ((readBack & smrMask) != unit->SIDMask) {
        ERROR("__CheckSIDBits: SID field rejected at %llx: expected %x, read %x",
              unit->Description.RegisterBase, unit->SIDMask, readBack);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EDEVFAULT);
        return OS_ECANCELLED;
    }
    return SMMU500WriteChecked(
        unit,
        SMMU500_SMR(unit->TestSlot),
        0,
        smrMask
    );
}

// Disable unused context banks and turn off speculative page-table prefetch.
// In preserve-firmware mode, firmware banks stay untouched and ACTLR lock
// rejections only warn.
static oserr_t
__ResetContextBanks(
    _In_ SMMU500Unit_t*            unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    uint32_t bankOffset;
    uint32_t control;
    uint32_t desired;
    oserr_t  status;

    for (uint32_t index = 0; index < unit->ContextCount; index++) {
        if (unit->StartMode == SMMU500StartPreserveFirmware &&
            unit->Contexts[index].State == SMMU500ContextBankFirmware) {
            continue;
        }

        if (DMAIOMMUDeadlineExpired(deadline)) {
            WARNING("__ResetContextBanks: unit %llx timed out at bank %u of %u",
                    unit->Description.RegisterBase, index, unit->ContextCount);
            return OS_ETIMEOUT;
        }

        bankOffset = __SMMU500ContextBankOffset(unit, index);
        status = SMMU500WriteChecked(
            unit,
            bankOffset + SMMU500_CB_SCTLR,
            0,
            SMMU500_SCTLR_FIELDS
        );
        if (status != OS_EOK) {
            return status;
        }

        control = __SMMU500Read32(unit->Base.Registers, bankOffset + SMMU500_CB_ACTLR);
        desired = control & ~SMMU500_ACTLR_PREFETCH;
        if (unit->StartMode == SMMU500StartPreserveFirmware) {
            uint32_t observed;

            __SMMU500Write32(unit->Base.Registers, bankOffset + SMMU500_CB_ACTLR, desired);
            __SMMU500Barrier();
            observed = __SMMU500Read32(unit->Base.Registers, bankOffset + SMMU500_CB_ACTLR);
            if ((observed & SMMU500_ACTLR_PREFETCH) != 0) {
                WARNING("__ResetContextBanks: bank %u ACTLR.CPRE remained set at %llx (read %x)",
                        index, unit->Description.RegisterBase, observed);
            }
        } else {
            status = SMMU500WriteChecked(
                unit,
                bankOffset + SMMU500_CB_ACTLR,
                desired,
                SMMU500_ACTLR_PREFETCH
            );
            if (status != OS_EOK) {
                return status;
            }
        }
    }
    return OS_EOK;
}

// Reset hardware into a clean baseline (or preserve firmware entries) before
// marking the unit Ready.
static oserr_t
__StartHardware(
    _In_ SMMU500Unit_t*            unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    status = SMMU500SyncWait(unit, deadline);
    if (status != OS_EOK) {
        return status;
    }

    if (DMAIOMMUDeadlineExpired(deadline)) {
        WARNING("__StartHardware: unit %llx timed out before initialization", unit->Description.RegisterBase);
        return OS_ETIMEOUT;
    }

    if (unit->StartMode == SMMU500StartPreserveFirmware) {
        status = __ScanFirmwareState(unit);
        if (status != OS_EOK) {
            return status;
        }
        status = SMMU500FaultCheck(unit);
        if (status != OS_EOK) {
            return status;
        }
    } else {
        unit->TestSlot = unit->SlotCount != 0 ? 0 : UINT32_MAX;
    }

    unit->StartProgress = SMMU500Initializing;

    // In reset-all mode, check all banks for firmware failures before changing
    // bank rules. Preserve mode checked GFSR above and leaves firmware banks alone.
    if (unit->StartMode == SMMU500StartResetAll) {
        status = SMMU500FaultCheckAll(unit);
        if (status != OS_EOK) {
            return status;
        }
    }

    SMMU500FaultRegisterInterrupts(unit);

    if (unit->StartMode == SMMU500StartPreserveFirmware) {
        status = __WritePreservedControls(unit);
    } else {
        status = __WriteFaultingControls(unit);
    }
    if (status != OS_EOK) {
        SMMU500FaultUnregisterInterrupts(unit);
        return status;
    }

    status = __ClearCacheControls(unit);
    if (status != OS_EOK) {
        SMMU500FaultUnregisterInterrupts(unit);
        return status;
    }

    status = __ResetSlots(unit, deadline);
    if (status != OS_EOK) {
        SMMU500FaultUnregisterInterrupts(unit);
        return status;
    }

    status = __CheckSIDBits(unit);
    if (status != OS_EOK) {
        SMMU500FaultUnregisterInterrupts(unit);
        return status;
    }

    status = __ResetContextBanks(unit, deadline);
    if (status != OS_EOK) {
        SMMU500FaultUnregisterInterrupts(unit);
        return status;
    }

    // Check for unit failures triggered during setup before moving to Ready.
    status = SMMU500FaultCheckAll(unit);
    if (status != OS_EOK) {
        SMMU500FaultUnregisterInterrupts(unit);
        return status;
    }

    unit->StartProgress = SMMU500StartupSync;
    SMMU500SyncPrepare(&unit->StartupSync, SMMU500SyncAll, 0);

    status = SMMU500SyncRun(unit, &unit->StartupSync, deadline);
    if (status != OS_EOK) {
        SMMU500FaultUnregisterInterrupts(unit);
        return status;
    }

    unit->StartProgress = SMMU500StartupComplete;
    return OS_EOK;
}

// Allocate the control memory pool, then initialize hardware within one 100 ms
// wait budget. The budget begins after the allocation and covers the hardware
// waits only. Allocating, mapping and zeroing the pool is CPU work, and on a
// busy system it can take long enough to use up a budget that is meant for
// the hardware. Called with the unit mutex held.
static oserr_t
__StartLocked(
    _In_ void* context)
{
    SMMU500Unit_t*     unit = context;
    DMAIOMMUDeadline_t deadline;
    oserr_t            status;

    status = DMAIOMMUUnitCheck(unit->Base.Backend);
    if (status != OS_EOK) {
        return status;
    }

    status = DMAIOMMUMemoryInitialize(
        &unit->Base.Memory,
        ARM_SMMU_MEMORY_POOL_SIZE,
        unit->Stage2.PhysicalLimit
    );
    if (status != OS_EOK) {
        ERROR("__StartLocked: allocating control arena at %llx failed: %u",
              unit->Description.RegisterBase, status);
        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {
            DMAIOMMUUnitBaseFail(&unit->Base, status);
        }
        return status;
    }

    // Nothing has been written to the hardware yet. If the budget cannot
    // begin, the start fails and SMMU500UnitDestroy frees the pool without
    // stopping the hardware.
    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    status = __StartHardware(unit, &deadline);
    if (status != OS_EOK) {
        ERROR("__StartLocked: startup at %llx failed in phase %u: %u",
              unit->Description.RegisterBase, (uint32_t)unit->StartProgress, status);
        return status;
    }

    status = DMAIOMMUUnitCheck(unit->Base.Backend);
    if (status != OS_EOK) {
        WARNING("__StartLocked: unit failed during startup at %llx", unit->Description.RegisterBase);
    }
    return status;
}

oserr_t
SMMU500UnitStart(
    _In_ SMMU500Unit_t* unit)
{
    if (unit == NULL) {
        WARNING("SMMU500UnitStart: missing unit");
        return OS_EINVALPARAMS;
    }
    return DMAIOMMUUnitBaseStart(&unit->Base, __StartLocked, unit);
}

DMAIOMMUUnit_t*
SMMU500UnitGetBackend(
    _In_ SMMU500Unit_t* unit)
{
    return unit == NULL ? NULL : unit->Base.Backend;
}

// Fault poll callback run inside DMAIOMMUUnitBasePoll with the unit mutex held.
static oserr_t
__PollLocked(
    _In_  void*            context,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    return SMMU500FaultPoll(context, faults, capacity, countOut);
}

oserr_t
SMMU500UnitPoll(
    _In_  SMMU500Unit_t*   unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    if (unit == NULL) {
        if (countOut != NULL) {
            *countOut = 0;
        }
        ERROR("SMMU500UnitPoll: missing unit");
        return OS_EINVALPARAMS;
    }

    return DMAIOMMUUnitBasePoll(&unit->Base, __PollLocked, unit, faults, capacity, countOut);
}

// Switch remaining Vali-managed stream slots to fault mode, resuming from
// CloseIndex if a previous shutdown attempt timed out.
static oserr_t
__StopSlots(
    _In_ SMMU500Unit_t*            unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    while (unit->CloseIndex < unit->SlotCount) {
        if (unit->StartMode == SMMU500StartPreserveFirmware &&
            unit->Slots[unit->CloseIndex].State == SMMU500SlotFirmware) {
            unit->CloseIndex++;
            continue;
        }

        if (DMAIOMMUDeadlineExpired(deadline)) {
            WARNING("__StopSlots: unit %llx timed out at slot %u of %u",
                    unit->Description.RegisterBase, unit->CloseIndex, unit->SlotCount);
            return OS_ETIMEOUT;
        }

        status = SMMU500SlotSetFault(unit, unit->CloseIndex);
        if (status != OS_EOK) {
            return status;
        }
        unit->CloseIndex++;
    }
    return OS_EOK;
}

// Turn off remaining Vali-managed context banks, resuming from CloseIndex after
// a timeout.
static oserr_t
__StopBanks(
    _In_ SMMU500Unit_t*            unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    uint32_t bankOffset;
    oserr_t  status;

    while (unit->CloseIndex < unit->ContextCount) {
        if (unit->StartMode == SMMU500StartPreserveFirmware &&
            unit->Contexts[unit->CloseIndex].State == SMMU500ContextBankFirmware) {
            unit->CloseIndex++;
            continue;
        }

        if (DMAIOMMUDeadlineExpired(deadline)) {
            WARNING("__StopBanks: unit %llx timed out at bank %u of %u",
                    unit->Description.RegisterBase, unit->CloseIndex, unit->ContextCount);
            return OS_ETIMEOUT;
        }

        bankOffset = __SMMU500ContextBankOffset(unit, unit->CloseIndex);
        
        status = SMMU500WriteChecked(
            unit,
            bankOffset + SMMU500_CB_SCTLR,
            0,
            SMMU500_SCTLR_FIELDS
        );
        if (status != OS_EOK) {
            return status;
        }
        unit->CloseIndex++;
    }
    return OS_EOK;
}

// Shut down hardware in resumable steps: wait for any active sync, set global
// CR0 fault controls (disabling Vali fault interrupts), fault Vali-managed
// stream slots, disable Vali-managed context banks, and flush the TLB before
// releasing control memory.
static oserr_t
__StopHardware(
    _In_ SMMU500Unit_t*            unit,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    status = SMMU500SyncWait(unit, deadline);
    if (status != OS_EOK) {
        return status;
    }

    if (unit->CloseProgress == SMMU500CloseInitial) {
        SpinlockAcquireIrq(&unit->FaultLock);
        SMMU500FaultDisableGlobalInterrupts(unit);
        unit->ManagedBanks[0] = 0;
        unit->ManagedBanks[1] = 0;
        SpinlockReleaseIrq(&unit->FaultLock);

        if (unit->StartMode == SMMU500StartPreserveFirmware) {
            status = __WritePreservedControls(unit);
        } else {
            status = __WriteFaultingControls(unit);
        }
        if (status != OS_EOK) {
            return status;
        }
        unit->CloseProgress = SMMU500CloseSlots;
    }

    if (unit->CloseProgress == SMMU500CloseSlots) {
        status = __StopSlots(unit, deadline);
        if (status != OS_EOK) {
            return status;
        }
        unit->CloseProgress = SMMU500CloseBanks;
        unit->CloseIndex = 0;
    }

    if (unit->CloseProgress == SMMU500CloseBanks) {
        status = __StopBanks(unit, deadline);
        if (status != OS_EOK) {
            return status;
        }
        SMMU500SyncPrepare(&unit->ShutdownSync, SMMU500SyncAll, 0);
        unit->CloseProgress = SMMU500CloseSync;
    }

    status = SMMU500SyncRun(unit, &unit->ShutdownSync, deadline);
    if (status != OS_EOK) {
        return status;
    }

    SMMU500FaultUnregisterInterrupts(unit);
    unit->CloseProgress = SMMU500CloseMemory;
    return OS_EOK;
}

oserr_t
SMMU500UnitStop(
    _In_ SMMU500Unit_t* unit)
{
    if (unit == NULL) {
        return OS_EINVALPARAMS;
    }

    // Lockless shutdown path called after all other CPUs are halted. Only
    // touch hardware if Start wrote registers, and leave firmware-owned slots
    // and banks untouched in preserve mode.
    if (unit->StartProgress == SMMU500NoWrites) {
        return OS_EOK;
    }

    if (unit->GlobalIrqBits != 0) {
        uint32_t control = __SMMU500Read32(unit->Base.Registers, SMMU500_CR0);

        __SMMU500Write32(unit->Base.Registers, SMMU500_CR0, control & ~unit->GlobalIrqBits);
        __SMMU500Barrier();
    }

    for (uint32_t slot = 0; slot < unit->SlotCount; slot++) {
        if (unit->StartMode == SMMU500StartPreserveFirmware &&
            unit->Slots[slot].State == SMMU500SlotFirmware) {
            continue;
        }
        __SMMU500Write32(unit->Base.Registers, SMMU500_S2CR(slot), SMMU500_S2CR_FAULT);
        __SMMU500Barrier();
        __SMMU500Write32(unit->Base.Registers, SMMU500_SMR(slot), 0);
    }

    for (uint32_t bank = 0; bank < unit->ContextCount; bank++) {
        if (unit->StartMode == SMMU500StartPreserveFirmware &&
            unit->Contexts[bank].State == SMMU500ContextBankFirmware) {
            continue;
        }
        __SMMU500Write32(unit->Base.Registers,
                         __SMMU500ContextBankOffset(unit, bank) + SMMU500_CB_SCTLR,
                         0);
    }
    __SMMU500Barrier();
    return OS_EOK;
}

// Stop hardware if startup wrote any registers, then free the control memory
// pool. Held under the unit mutex. Probe-only units skip register writes.
static oserr_t
__ShutdownLocked(
    _In_ void* context)
{
    SMMU500Unit_t*     unit = context;
    DMAIOMMUDeadline_t deadline;
    oserr_t            status;

    if (unit->StartProgress != SMMU500NoWrites && unit->CloseProgress != SMMU500CloseMemory) {
        status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);
        if (status != OS_EOK) {
            return status;
        }

        status = __StopHardware(unit, &deadline);
        if (status != OS_EOK) {
            ERROR("__ShutdownLocked: hardware shutdown at %llx failed: %u",
                  unit->Description.RegisterBase, status);
            return status;
        }
    }

    status = DMAIOMMUMemoryDestroy(&unit->Base.Memory);
    if (status != OS_EOK) {
        ERROR("__ShutdownLocked: arena destruction at %llx failed: %u",
              unit->Description.RegisterBase, status);
    }
    return status;
}

oserr_t
SMMU500UnitDestroy(
    _InOut_ SMMU500Unit_t** unit)
{
    SMMU500Unit_t* unitToDestroy;
    oserr_t        status;

    if (unit == NULL || *unit == NULL) {
        return OS_EOK;
    }
    
    unitToDestroy = *unit;
    
    // Keep unitToDestroy and *unit intact if teardown times out or stays
    // pinned so callers can inspect diagnostics or retry Destroy later.
    status = DMAIOMMUUnitBaseDestroy(
        &unitToDestroy->Base,
        __ShutdownLocked,
        unitToDestroy
    );
    if (status != OS_EOK) {
        return status;
    }
    kfree(unitToDestroy->Slots);
    kfree(unitToDestroy->Contexts);
    kfree(unitToDestroy);
    
    *unit = NULL;
    return OS_EOK;
}
