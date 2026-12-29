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
 * GICv3 ITS bring-up and tables (see <arm64/gic-its.h>)
 *
 * Every table comes from the device memory pool, as the LPI tables do
 * (lpi/lpi.c). The CPU reaches pool memory through its physical address
 * (Arm64RamKernelAddress), as the pool always lies below the identity limit
 * (device-pool.c).
 */

#include <arch/types.h>
#include <arch/cache.h>
#include <component/cpu.h>
#include <component/memory.h>
#include <debug.h>
#include <heap.h>
#include <machine.h>
#include <string.h>

#include <arm64/cpu.h>
#include <arm64/lpi.h>
#include <arm64/memory.h>
#include <arm64/platform.h>
#include <arm64/poll.h>
#include "its-unit.h"
#include "its-registers.h"

// The largest table the kernel gives an ITS: a flat device table, or the
// first level of a two-level one. A flat table of this size covers 16384
// DeviceIDs with 8-byte entries.
#define ITS_TABLE_SIZE_LIMIT 0x20000U

// The page size asked for in each GITS_BASER<n>. Larger pages mean fewer
// second level pages of the device table. An ITS that does not support it
// answers with another size, which is then used.
#define ITS_WANTED_PAGE_SIZE GITS_BASER_PAGE_SIZE_64K

// The steps of bringing up one unit, in the order they run. Each one is a
// function below. A unit that fails before ItsStepEnable never read its
// tables, so they are freed. From ItsStepEnable on the ITS may use them, and
// they are kept.
enum __ItsBringUpStep {
    ItsStepMapRegisters = 1,
    ItsStepDisable,
    ItsStepReadFeatures,
    ItsStepSetupTables,
    ItsStepSetupCommandQueue,
    ItsStepEnable,
    ItsStepMapCollection
};

static const char* const g_stepNames[] = {
    [ItsStepMapRegisters]      = "map the registers",
    [ItsStepDisable]           = "turn off what firmware left on",
    [ItsStepReadFeatures]      = "read GITS_TYPER",
    [ItsStepSetupTables]       = "set up the tables",
    [ItsStepSetupCommandQueue] = "set up the command queue",
    [ItsStepEnable]            = "enable the unit",
    [ItsStepMapCollection]     = "bind collection 0 to the boot CPU"
};

/**
 * @brief The redistributor that receives LPIs: the boot CPU's.
 *
 * Physical:        Physical address of its frames.
 * ProcessorNumber: GICR_TYPER.Processor_Number.
 */
struct __ItsTarget {
    uint64_t Physical;
    uint64_t ProcessorNumber;
};

// One record per MADT entry, in MADT order. Created once by
// Arm64ItsInitialize and kept until shutdown.
static Arm64ItsUnit_t* g_itsUnits;
static unsigned int    g_itsUnitCount;

// Read where the calling CPU's redistributor is, and its processor number.
// Requires the GICv3 backend to have mapped the redistributor.
static void
__ReadTarget(
    _Out_ struct __ItsTarget* target)
{
    ArchCpuCoreBlock_t* core = CpuCorePlatformBlock(CpuCoreCurrent());
    uint64_t                type;

    type = __ItsRead64(core->Gic.Redistributor, GITS_TARGET_GICR_TYPER);
    target->Physical        = core->Gic.RedistributorPhysical;
    target->ProcessorNumber = (type >> GITS_TARGET_PROCESSOR_NUMBER_SHIFT) & GITS_TARGET_PROCESSOR_NUMBER_MASK;
}

// Step 1. Map the control and translation frames, and check that the unit is
// a GICv3 or GICv4 ITS that raises physical LPIs. The mapping is never
// removed, also when a later step fails, as Device mappings are kept for good.
static oserr_t
__MapRegisters(
    _In_ Arm64ItsUnit_t* unit)
{
    uint32_t architecture;
    uint64_t type;

    unit->Registers = Arm64MapDevice(unit->Description->Base, GITS_REGISTERS_SIZE);
    if (!unit->Registers) {
        ERROR("__MapRegisters: GICv3 ITS %u: mapping %u bytes at %llx failed",
            unit->Description->Identifier, GITS_REGISTERS_SIZE, unit->Description->Base);
        return OS_EOOM;
    }

    architecture = __ItsRead32(unit->Registers, GITS_PIDR2) & GITS_PIDR2_ARCH_MASK;
    if (architecture != GITS_PIDR2_ARCH_V3 && architecture != GITS_PIDR2_ARCH_V4) {
        ERROR("__MapRegisters: GICv3 ITS %u: unsupported revision, GITS_PIDR2 %x",
            unit->Description->Identifier, __ItsRead32(unit->Registers, GITS_PIDR2));
        return OS_ENOTSUPPORTED;
    }

    type = __ItsRead64(unit->Registers, GITS_TYPER);
    if (!(type & GITS_TYPER_PHYSICAL)) {
        ERROR("__MapRegisters: GICv3 ITS %u: no physical LPIs, GITS_TYPER %llx",
            unit->Description->Identifier, type);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Step 2. The tables and the queue may only be changed while the unit is off
// and has finished every memory access (Quiescent). Firmware may have left
// the unit on, so turn it off and wait for Quiescent, for at most one second.
static oserr_t
__DisableUnit(
    _In_ Arm64ItsUnit_t* unit)
{
    struct Arm64Poll wait;
    uint32_t         control;
    oserr_t          status;

    control = __ItsRead32(unit->Registers, GITS_CTLR);
    if (!(control & GITS_CTLR_ENABLED) && (control & GITS_CTLR_QUIESCENT)) {
        return OS_EOK;
    }

    if (control & GITS_CTLR_ENABLED) {
        __ItsWrite32(unit->Registers, GITS_CTLR, control & ~GITS_CTLR_ENABLED);
    }

    status = Arm64PollStart(&wait);
    if (status != OS_EOK) {
        ERROR("__DisableUnit: GICv3 ITS %u: the CPU counter has no frequency: %u",
            unit->Description->Identifier, status);
        return status;
    }

    while (!(__ItsRead32(unit->Registers, GITS_CTLR) & GITS_CTLR_QUIESCENT)) {
        if (Arm64PollExpired(&wait)) {
            ERROR("__DisableUnit: GICv3 ITS %u: not quiescent after one second, GITS_CTLR %x (was %x)",
                unit->Description->Identifier, __ItsRead32(unit->Registers, GITS_CTLR), control);
            return OS_ETIMEOUT;
        }
    }
    return OS_EOK;
}

// Step 3. Read what the unit supports, and how commands name the boot CPU's
// redistributor. GITS_TYPER.PTA 1 names it by its physical address, of which
// the RDbase field holds bits 51:16. PTA 0 names it by its processor number.
static void
__ReadFeatures(
    _In_ Arm64ItsUnit_t*           unit,
    _In_ const struct __ItsTarget* target)
{
    uint64_t type = __ItsRead64(unit->Registers, GITS_TYPER);

    unit->IttEntrySize    = (unsigned int)((type >> GITS_TYPER_ITT_ENTRY_SIZE_SHIFT) & GITS_TYPER_ITT_ENTRY_SIZE_MASK) + 1;
    unit->EventIdBits     = (unsigned int)((type >> GITS_TYPER_EVENT_ID_BITS_SHIFT) & GITS_TYPER_EVENT_ID_BITS_MASK) + 1;
    unit->DeviceIdBits    = (unsigned int)((type >> GITS_TYPER_DEVICE_ID_BITS_SHIFT) & GITS_TYPER_DEVICE_ID_BITS_MASK) + 1;
    unit->CollectionCount = (unsigned int)((type >> GITS_TYPER_HCC_SHIFT) & GITS_TYPER_HCC_MASK);
    if (type & GITS_TYPER_PTA) {
        unit->Target = target->Physical >> ITS_COMMAND_TARGET_SHIFT;
    } else {
        unit->Target = target->ProcessorNumber;
    }
}

// The cache and shareability fields for a table in memory, chosen the same
// way as for the LPI tables in gicv3.c: write-back cacheable and inner
// shareable when the CPU caches the pool, else non-cacheable and
// non-shareable.
static uint64_t
__TableAttributes(
    _In_ const struct SystemMemoryAllocation* memory)
{
    if (memory->Cached) {
        return GITS_BASE_WRITE_BACK | GITS_BASE_INNER_SHAREABLE;
    }
    return GITS_BASE_NON_CACHEABLE;
}

// Write GITS_CBASER or one GITS_BASER<n> (offset, named by name) and read it
// back. keptFields are the fields the ITS must keep as written. The cache
// fields may come back different, as they can be fixed in hardware. An ITS
// that answers non-shareable for a table the CPU caches does not see the CPU
// cache, so the table is then given as non-cacheable. The CPU writes the
// table back to RAM whenever the pool is cached, which is what such an ITS
// needs.
static oserr_t
__WriteTableRegister(
    _In_ Arm64ItsUnit_t* unit,
    _In_ unsigned int    offset,
    _In_ const char*     name,
    _In_ uint64_t        value,
    _In_ uint64_t        keptFields)
{
    uint64_t readBack;

    __ItsWrite64(unit->Registers, offset, value);
    readBack = __ItsRead64(unit->Registers, offset);
    if ((value & GITS_BASE_SHAREABILITY_MASK) && !(readBack & GITS_BASE_SHAREABILITY_MASK)) {
        value &= ~(GITS_BASE_INNER_CACHE_MASK | GITS_BASE_SHAREABILITY_MASK);
        value |= GITS_BASE_NON_CACHEABLE;
        __ItsWrite64(unit->Registers, offset, value);
        readBack = __ItsRead64(unit->Registers, offset);
    }

    if ((readBack & keptFields) != (value & keptFields)) {
        ERROR("__WriteTableRegister: GICv3 ITS %u: %s reads back %llx after %llx was written",
            unit->Description->Identifier, name, readBack, value);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
Arm64ItsAllocateTable(
    _In_  Arm64ItsUnit_t*                unit,
    _In_  const char*                    name,
    _In_  size_t                         length,
    _In_  size_t                         alignment,
    _Out_ struct SystemMemoryAllocation* memory)
{
    oserr_t status;

    status = SystemMemoryAllocateDevice(
        &GetMachine()->PhysicalMemory,
        length,
        alignment,
        0,
        memory
    );
    if (status != OS_EOK) {
        ERROR("Arm64ItsAllocateTable: GICv3 ITS %u: allocating the %s (%llu bytes, %llu aligned) failed: %u",
            unit->Description->Identifier, name, (uint64_t)length, (uint64_t)alignment, status);
        return status;
    }

    memset((void*)Arm64RamKernelAddress(memory->PhysicalBase), 0, memory->Length);
    if (memory->Cached) {
        ArchDataCacheCleanInvalidate(memory->PhysicalBase, memory->Length);
    }
    return OS_EOK;
}

// Give a table back to the device pool. An empty record is accepted as
// nothing to do. A table that cannot be given back is logged and never used
// again.
static void
__ReleaseTable(
    _In_    Arm64ItsUnit_t*                unit,
    _In_    const char*                    name,
    _InOut_ struct SystemMemoryAllocation* memory)
{
    uint64_t physical = memory->PhysicalBase;
    oserr_t  status;

    status = SystemMemoryReleaseAllocation(memory);
    if (status != OS_EOK) {
        ERROR("__ReleaseTable: GICv3 ITS %u: releasing the %s at %llx failed: %u",
            unit->Description->Identifier, name, physical, status);
    }
}

// Read the page size the ITS gives a table: Page_Size of the GITS_BASER<n>
// value. Returns OS_ENOTSUPPORTED for the reserved value 3.
static oserr_t
__ReadPageSize(
    _In_  Arm64ItsUnit_t* unit,
    _In_  unsigned int    index,
    _In_  uint64_t        value,
    _Out_ unsigned int*   pageSizeOut)
{
    static const unsigned int pageSizes[] = {
        [GITS_BASER_PAGE_SIZE_4K]  = 0x1000U,
        [GITS_BASER_PAGE_SIZE_16K] = 0x4000U,
        [GITS_BASER_PAGE_SIZE_64K] = 0x10000U
    };
    unsigned int field = (unsigned int)((value & GITS_BASER_PAGE_SIZE_MASK) >> GITS_BASER_PAGE_SIZE_SHIFT);

    if (field >= sizeof(pageSizes) / sizeof(pageSizes[0])) {
        ERROR("__ReadPageSize: GICv3 ITS %u: GITS_BASER%u %llx has a reserved page size",
            unit->Description->Identifier, index, value);
        return OS_ENOTSUPPORTED;
    }
    *pageSizeOut = pageSizes[field];
    return OS_EOK;
}

// Ask GITS_BASER<n> for the wanted page size, and for extra (Indirect or 0),
// with Valid clear, and return what the ITS kept. Page_Size and Indirect can
// be fixed in hardware, so the answer is what the table must use. The ITS is
// off, so it does not use the register yet.
static uint64_t
__ProbeTableRegister(
    _In_ Arm64ItsUnit_t* unit,
    _In_ unsigned int    index,
    _In_ uint64_t        extra)
{
    __ItsWrite64(
        unit->Registers,
        GITS_BASER(index),
        ((uint64_t)ITS_WANTED_PAGE_SIZE << GITS_BASER_PAGE_SIZE_SHIFT) | extra
    );
    return __ItsRead64(unit->Registers, GITS_BASER(index));
}

// Round length up to a whole number of pages.
static size_t
__RoundToPages(
    _In_ uint64_t     length,
    _In_ unsigned int pageSize)
{
    return (size_t)((length + pageSize - 1) / pageSize * pageSize);
}

// Decide how the device table is laid out, from the number of DeviceID bits,
// the entry size and page size the ITS gives, and whether it accepts a
// two-level table:
//   The whole DeviceID range fits in ITS_TABLE_SIZE_LIMIT: flat.
//   Else, with Indirect accepted: two levels. The first level has one 8-byte
//     entry per second level page, and is cut off at ITS_TABLE_SIZE_LIMIT.
//   Else: flat, cut off at ITS_TABLE_SIZE_LIMIT.
// DeviceIdCount says how many DeviceIDs the result covers.
static void
__PlanDeviceTable(
    _In_  unsigned int                deviceIdBits,
    _In_  unsigned int                entrySize,
    _In_  unsigned int                pageSize,
    _In_  bool                        indirect,
    _Out_ struct Arm64ItsDeviceTable* table)
{
    uint64_t deviceIds = 1ULL << deviceIdBits;
    uint64_t flatSize = deviceIds * entrySize;
    uint64_t level1Entries;

    table->PageSize  = pageSize;
    table->EntrySize = entrySize;
    if (flatSize <= ITS_TABLE_SIZE_LIMIT) {
        table->Layout        = Arm64ItsDeviceTableFlat;
        table->TableSize     = __RoundToPages(flatSize, pageSize);
        table->DeviceIdCount = deviceIds;
        return;
    }

    if (!indirect) {
        table->Layout        = Arm64ItsDeviceTableFlat;
        table->TableSize     = ITS_TABLE_SIZE_LIMIT;
        table->DeviceIdCount = ITS_TABLE_SIZE_LIMIT / entrySize;
        return;
    }

    table->Layout           = Arm64ItsDeviceTableTwoLevel;
    table->DeviceIdsPerPage = pageSize / entrySize;
    level1Entries = (deviceIds + table->DeviceIdsPerPage - 1) / table->DeviceIdsPerPage;
    if (level1Entries > ITS_TABLE_SIZE_LIMIT / GITS_LEVEL1_ENTRY_SIZE) {
        level1Entries = ITS_TABLE_SIZE_LIMIT / GITS_LEVEL1_ENTRY_SIZE;
    }
    table->TableSize     = __RoundToPages(level1Entries * GITS_LEVEL1_ENTRY_SIZE, pageSize);
    table->DeviceIdCount = level1Entries * table->DeviceIdsPerPage;
    if (table->DeviceIdCount > deviceIds) {
        table->DeviceIdCount = deviceIds;
    }
}

// The GITS_BASER<n> value that hands a table to the ITS: Valid, the cache
// fields, the page size, the address, and the number of pages minus one.
static uint64_t
__TableRegisterValue(
    _In_ const struct SystemMemoryAllocation* memory,
    _In_ uint64_t                             probed,
    _In_ size_t                               tableSize,
    _In_ unsigned int                         pageSize)
{
    return GITS_BASE_VALID | __TableAttributes(memory) | (probed & GITS_BASER_PAGE_SIZE_MASK) |
        memory->PhysicalBase | (tableSize / pageSize - 1);
}

// The fields of GITS_BASER<n> that the ITS must keep as they were written.
#define ITS_BASER_KEPT_FIELDS (GITS_BASE_VALID | GITS_BASER_INDIRECT | GITS_BASER_PAGE_SIZE_MASK | \
    GITS_BASER_ADDRESS_MASK | GITS_BASER_SIZE_MASK)

// Give the unit its device table through GITS_BASER<index>, whose value
// before any write is current. The page size and Indirect are probed first,
// then the table is planned, allocated and handed over.
static oserr_t
__SetupDeviceTable(
    _In_ Arm64ItsUnit_t* unit,
    _In_ unsigned int    index,
    _In_ uint64_t        current)
{
    struct Arm64ItsDeviceTable* table = &unit->DeviceTable;
    unsigned int                entrySize;
    unsigned int                pageSize;
    uint64_t                    probed;
    uint64_t                    value;
    oserr_t                     status;

    entrySize = (unsigned int)((current >> GITS_BASER_ENTRY_SIZE_SHIFT) & GITS_BASER_ENTRY_SIZE_MASK) + 1;
    probed = __ProbeTableRegister(unit, index, GITS_BASER_INDIRECT);
    status = __ReadPageSize(unit, index, probed, &pageSize);
    if (status != OS_EOK) {
        return status;
    }

    __PlanDeviceTable(unit->DeviceIdBits, entrySize, pageSize, (probed & GITS_BASER_INDIRECT) != 0, table);
    status = Arm64ItsAllocateTable(unit, "device table", table->TableSize, pageSize, &table->Memory);
    if (status != OS_EOK) {
        return status;
    }

    value = __TableRegisterValue(&table->Memory, probed, table->TableSize, pageSize);
    if (table->Layout == Arm64ItsDeviceTableTwoLevel) {
        value |= GITS_BASER_INDIRECT;
    }
    return __WriteTableRegister(unit, GITS_BASER(index), "GITS_BASER (devices)", value, ITS_BASER_KEPT_FIELDS);
}

// Give the unit its collection table through GITS_BASER<index>. One page of
// the ITS page size holds far more entries than the one collection in use.
static oserr_t
__SetupCollectionTable(
    _In_ Arm64ItsUnit_t* unit,
    _In_ unsigned int    index)
{
    unsigned int pageSize;
    uint64_t     probed;
    oserr_t      status;

    probed = __ProbeTableRegister(unit, index, 0);
    status = __ReadPageSize(unit, index, probed, &pageSize);
    if (status != OS_EOK) {
        return status;
    }

    status = Arm64ItsAllocateTable(unit, "collection table", pageSize, pageSize, &unit->CollectionTable);
    if (status != OS_EOK) {
        return status;
    }

    return __WriteTableRegister(
        unit,
        GITS_BASER(index),
        "GITS_BASER (collections)",
        __TableRegisterValue(&unit->CollectionTable, probed, pageSize, pageSize),
        ITS_BASER_KEPT_FIELDS
    );
}

// Step 4. Go through GITS_BASER0 to 7. The device table and the collection
// table get memory. Every other table type stays invalid, so Valid is
// cleared in case firmware left it set. A register of type 0 is not
// implemented and is not written. The unit must have one device table, and a
// collection table unless it holds collections in itself (GITS_TYPER.HCC).
static oserr_t
__SetupTables(
    _In_ Arm64ItsUnit_t* unit)
{
    unsigned int deviceTables = 0;
    unsigned int collectionTables = 0;
    unsigned int index;
    uint64_t     value;
    unsigned int type;
    oserr_t      status = OS_EOK;

    for (index = 0; index < GITS_BASER_COUNT; index++) {
        value = __ItsRead64(unit->Registers, GITS_BASER(index));
        type = (unsigned int)((value >> GITS_BASER_TYPE_SHIFT) & GITS_BASER_TYPE_MASK);
        if (type == GITS_BASER_TYPE_NONE) {
            continue;
        }

        if (type == GITS_BASER_TYPE_DEVICE) {
            deviceTables++;
            if (deviceTables > 1) {
                ERROR("__SetupTables: GICv3 ITS %u: GITS_BASER%u %llx is a second device table",
                    unit->Description->Identifier, index, value);
                return OS_ENOTSUPPORTED;
            }
            status = __SetupDeviceTable(unit, index, value);
        } else if (type == GITS_BASER_TYPE_COLLECTION) {
            collectionTables++;
            if (collectionTables > 1) {
                ERROR("__SetupTables: GICv3 ITS %u: GITS_BASER%u %llx is a second collection table",
                    unit->Description->Identifier, index, value);
                return OS_ENOTSUPPORTED;
            }
            status = __SetupCollectionTable(unit, index);
        } else {
            __ItsWrite64(unit->Registers, GITS_BASER(index), 0);
        }

        if (status != OS_EOK) {
            return status;
        }
    }

    if (!deviceTables) {
        ERROR("__SetupTables: GICv3 ITS %u: no GITS_BASER register holds a device table",
            unit->Description->Identifier);
        return OS_ENOTSUPPORTED;
    }

    if (!collectionTables && !unit->CollectionCount) {
        ERROR("__SetupTables: GICv3 ITS %u: no collection table, and GITS_TYPER %llx holds no collections",
            unit->Description->Identifier, __ItsRead64(unit->Registers, GITS_TYPER));
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Step 5. Give the unit its command queue: one zeroed 4 KiB page, 64 KiB
// aligned. Writing GITS_CBASER sets the read offset to 0, and GITS_CWRITER
// is set to 0 to match, so the queue starts empty.
static oserr_t
__SetupCommandQueue(
    _In_ Arm64ItsUnit_t* unit)
{
    struct SystemMemoryAllocation* queue = &unit->CommandQueue;
    uint64_t                       value;
    oserr_t                        status;

    status = Arm64ItsAllocateTable(
        unit,
        "command queue",
        ARM64_ITS_COMMAND_QUEUE_SIZE,
        ARM64_ITS_COMMAND_QUEUE_ALIGNMENT,
        queue
    );
    if (status != OS_EOK) {
        return status;
    }

    // Size holds the number of 4 KiB pages minus one, so 0 for one page.
    value = GITS_BASE_VALID | __TableAttributes(queue) | queue->PhysicalBase |
        (ARM64_ITS_COMMAND_QUEUE_SIZE / 0x1000U - 1);
    status = __WriteTableRegister(
        unit,
        GITS_CBASER,
        "GITS_CBASER",
        value,
        GITS_BASE_VALID | GITS_CBASER_ADDRESS_MASK | GITS_CBASER_SIZE_MASK
    );
    if (status != OS_EOK) {
        return status;
    }

    __ItsWrite64(unit->Registers, GITS_CWRITER, 0);
    unit->CommandOffset = 0;
    return OS_EOK;
}

// Step 6. Turn the unit on. The tables and the queue must have reached RAM
// before the ITS may read them. Read Enabled back, as a unit that keeps it
// clear cannot be used.
static oserr_t
__EnableUnit(
    _In_ Arm64ItsUnit_t* unit)
{
    uint32_t control;

    // Quiescent is set while the unit is off. It is read only, so it is not
    // written back.
    ITS_BARRIER();
    control = __ItsRead32(unit->Registers, GITS_CTLR) & ~GITS_CTLR_QUIESCENT;
    __ItsWrite32(unit->Registers, GITS_CTLR, control | GITS_CTLR_ENABLED);
    control = __ItsRead32(unit->Registers, GITS_CTLR);
    if (!(control & GITS_CTLR_ENABLED)) {
        ERROR("__EnableUnit: GICv3 ITS %u: Enabled does not stay set, GITS_CTLR %x",
            unit->Description->Identifier, control);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Step 7. Bind collection 0 to the boot CPU's redistributor (MAPC), and wait
// until the redistributor has taken it in (SYNC). Arm64ItsSendCommands logs
// the queue registers when the unit does not run the commands.
static oserr_t
__MapBootCollection(
    _In_ Arm64ItsUnit_t* unit)
{
    struct Arm64ItsCommand commands[2];

    Arm64ItsCommandMapc(&commands[0], ARM64_ITS_BOOT_COLLECTION, unit->Target);
    Arm64ItsCommandSync(&commands[1], unit->Target);
    return Arm64ItsSendCommands(unit, commands, 2);
}

// End the bring-up of a unit that failed step with status. A unit that was
// never enabled gives its tables back. Its registers may keep pointing at
// them, which is harmless, as an ITS only reads its tables while Enabled is
// set, and a failed unit is never enabled again.
static void
__StopBringUp(
    _In_ Arm64ItsUnit_t*       unit,
    _In_ enum __ItsBringUpStep step,
    _In_ oserr_t               status)
{
    ERROR("GICv3 ITS %u at %llx failed in step %u (%s): %u, the unit is not used",
        unit->Description->Identifier, unit->Description->Base, step, g_stepNames[step], status);

    if (step < ItsStepEnable) {
        __ReleaseTable(unit, "command queue", &unit->CommandQueue);
        __ReleaseTable(unit, "collection table", &unit->CollectionTable);
        __ReleaseTable(unit, "device table", &unit->DeviceTable.Memory);
    }
    unit->State = Arm64ItsUnitFailed;
}

// Log the line that says a unit is ready, with everything it was set up with.
static void
__LogReadyUnit(
    _In_ const Arm64ItsUnit_t* unit)
{
    const struct Arm64ItsDeviceTable* table = &unit->DeviceTable;
    bool                              byAddress;

    byAddress = (__ItsRead64(unit->Registers, GITS_TYPER) & GITS_TYPER_PTA) != 0;
    DEBUG("GICv3 ITS on: id=%u base=%llx device-id-bits=%u event-id-bits=%u itt-entry-size=%u "
          "device-table=%s entry-size=%u page-size=%u device-ids=%llu collection-0=%s %llx",
        unit->Description->Identifier, unit->Description->Base, unit->DeviceIdBits,
        unit->EventIdBits, unit->IttEntrySize,
        table->Layout == Arm64ItsDeviceTableTwoLevel ? "two-level" : "flat",
        table->EntrySize, table->PageSize, table->DeviceIdCount,
        byAddress ? "redistributor" : "processor",
        byAddress ? unit->Target << ITS_COMMAND_TARGET_SHIFT : unit->Target);
}

// Bring up one unit, in the seven steps of the design. The order matters:
// the unit must be off and quiescent before its tables and queue are set
// up, and those must be set up before it is enabled. Commands only run once
// it is enabled. Runs on the boot CPU before any secondary CPU starts.
static void
__BringUpUnit(
    _In_ Arm64ItsUnit_t*           unit,
    _In_ const struct __ItsTarget* target)
{
    oserr_t status;

    unit->State = Arm64ItsUnitStarting;

    status = __MapRegisters(unit);
    if (status != OS_EOK) {
        __StopBringUp(unit, ItsStepMapRegisters, status);
        return;
    }

    status = __DisableUnit(unit);
    if (status != OS_EOK) {
        __StopBringUp(unit, ItsStepDisable, status);
        return;
    }

    __ReadFeatures(unit, target);

    status = __SetupTables(unit);
    if (status != OS_EOK) {
        __StopBringUp(unit, ItsStepSetupTables, status);
        return;
    }

    status = __SetupCommandQueue(unit);
    if (status != OS_EOK) {
        __StopBringUp(unit, ItsStepSetupCommandQueue, status);
        return;
    }

    status = __EnableUnit(unit);
    if (status != OS_EOK) {
        __StopBringUp(unit, ItsStepEnable, status);
        return;
    }

    status = __MapBootCollection(unit);
    if (status != OS_EOK) {
        __StopBringUp(unit, ItsStepMapCollection, status);
        return;
    }

    unit->State = Arm64ItsUnitReady;
    __LogReadyUnit(unit);
}

oserr_t
Arm64ItsInitialize(void)
{
    const struct Arm64GicDescription* gic = &g_arm64Platform.Gic;
    struct __ItsTarget                target;
    unsigned int                      i;

    if (!gic->ItsCount) {
        return OS_EOK;
    }

    g_itsUnits = kmalloc(gic->ItsCount * sizeof(Arm64ItsUnit_t));
    if (!g_itsUnits) {
        ERROR("Arm64ItsInitialize: allocating %u GICv3 ITS records failed", gic->ItsCount);
        return OS_EOOM;
    }

    memset(g_itsUnits, 0, gic->ItsCount * sizeof(Arm64ItsUnit_t));
    for (i = 0; i < gic->ItsCount; i++) {
        g_itsUnits[i].Description = &gic->ItsControllers[i];
        g_itsUnits[i].State = Arm64ItsUnitUnused;
        SpinlockConstruct(&g_itsUnits[i].Lock);
    }
    g_itsUnitCount = gic->ItsCount;

    // Without LPIs an ITS has nothing to raise. The GICv3 backend has
    // already logged why LPIs stay off, so the units stay unused quietly.
    if (!Arm64GicLpiTablesInUse()) {
        return OS_EOK;
    }

    // Only the boot CPU receives LPIs, and this runs on it.
    __ReadTarget(&target);
    for (i = 0; i < g_itsUnitCount; i++) {
        __BringUpUnit(&g_itsUnits[i], &target);
    }
    return OS_EOK;
}

oserr_t
Arm64ItsFindUnit(
    _In_  uint32_t         identifier,
    _Out_ Arm64ItsUnit_t** unitOut)
{
    unsigned int i;

    for (i = 0; i < g_itsUnitCount; i++) {
        if (g_itsUnits[i].Description->Identifier != identifier) {
            continue;
        }

        switch (g_itsUnits[i].State) {
            case Arm64ItsUnitReady:
                *unitOut = &g_itsUnits[i];
                return OS_EOK;
            case Arm64ItsUnitFailed:
                return OS_EDEVFAULT;
            default:
                return OS_ENOTSUPPORTED;
        }
    }
    return OS_ENOENT;
}

oserr_t
Arm64ItsCheckDeviceId(
    _In_ const Arm64ItsUnit_t* unit,
    _In_ uint32_t              deviceId)
{
    if (unit->State == Arm64ItsUnitFailed) {
        ERROR("Arm64ItsCheckDeviceId: GICv3 ITS %u failed, DeviceID %u is refused",
            unit->Description->Identifier, deviceId);
        return OS_EDEVFAULT;
    }

    if (unit->State != Arm64ItsUnitReady) {
        ERROR("Arm64ItsCheckDeviceId: GICv3 ITS %u is not in use (state %u), DeviceID %u is refused",
            unit->Description->Identifier, unit->State, deviceId);
        return OS_ENOTSUPPORTED;
    }

    if (deviceId >= unit->DeviceTable.DeviceIdCount) {
        ERROR("Arm64ItsCheckDeviceId: GICv3 ITS %u: DeviceID %u is past the device table, which covers %llu DeviceIDs",
            unit->Description->Identifier, deviceId, unit->DeviceTable.DeviceIdCount);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Allocate the second level page for first level entry index and link it,
// unless it is already linked. The ITS only reads a first level entry for a
// command that names a DeviceID in its range, and no such command has been
// sent before the entry is valid. The entry is one aligned 64-bit store, and
// Arm64ItsSendCommands issues a barrier before the ITS sees the next command.
// The page record is not kept, as the page is never given back.
static oserr_t
__LinkLevel2Page(
    _In_ Arm64ItsUnit_t* unit,
    _In_ uint64_t        index)
{
    struct Arm64ItsDeviceTable*   table = &unit->DeviceTable;
    struct SystemMemoryAllocation page = { 0 };
    uint64_t*                     level1;
    oserr_t                       status;

    level1 = (uint64_t*)Arm64RamKernelAddress(table->Memory.PhysicalBase);
    if (level1[index] & GITS_LEVEL1_VALID) {
        return OS_EOK;
    }

    status = Arm64ItsAllocateTable(unit, "device table page", table->PageSize, table->PageSize, &page);
    if (status != OS_EOK) {
        return status;
    }

    level1[index] = page.PhysicalBase | GITS_LEVEL1_VALID;
    if (table->Memory.Cached) {
        ArchDataCacheClean(table->Memory.PhysicalBase + index * GITS_LEVEL1_ENTRY_SIZE, GITS_LEVEL1_ENTRY_SIZE);
    }
    return OS_EOK;
}

oserr_t
Arm64ItsPrepareDeviceEntry(
    _In_ Arm64ItsUnit_t* unit,
    _In_ uint32_t        deviceId)
{
    oserr_t status;

    status = Arm64ItsCheckDeviceId(unit, deviceId);
    if (status != OS_EOK) {
        return status;
    }

    if (unit->DeviceTable.Layout == Arm64ItsDeviceTableFlat) {
        return OS_EOK;
    }
    return __LinkLevel2Page(unit, deviceId / unit->DeviceTable.DeviceIdsPerPage);
}
