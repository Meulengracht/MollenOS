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
 * GICv3 redistributor discovery, per-CPU interface setup, extended PPI reset,
 * and boot-CPU LPI table programming.
 */

#include <arch/types.h>
#include <arm64/layout.h>
#include "gicv3-internal.h"

// Extended PPIs in the SGI frame. ID 1056 is bit 32 of each one-bit array,
// so it is in the second register (offset + 4), and byte 32 of the priority
// array (offset + 32). They are only ever disabled and reset, never
// configured, so the trigger and routing arrays are not described.
static const struct __GicRegisterArrays g_extendedPpiRegisters = {
    .IdBase        = GIC_EXTENDED_PPI_BASE,
    .Group         = ARM64_GICD_IGROUPR + 4,
    .SetEnable     = ARM64_GICD_ISENABLER + 4,
    .ClearEnable   = ARM64_GICD_ICENABLER + 4,
    .ClearPending  = ARM64_GICD_ICPENDR + 4,
    .ClearActive   = GIC_ICACTIVER + 4,
    .Priority      = ARM64_GICD_IPRIORITYR + 32,
    .Configuration = 0,
    .Router        = 0
};

static uint32_t
__AffinityValue(
    _In_ uint64_t affinity)
{
    // MPIDR has Aff3 at [39:32] with a gap at [31:24]. GICR_TYPER puts Aff3
    // right above Aff2, so move it down to [31:24] to compare the two.
    return (uint32_t)(affinity & 0xffffff) | (uint32_t)((affinity >> 8) & 0xff000000);
}

static oserr_t
__MatchRedistributor(
    _In_  uint64_t                physical,
    _In_  ArchCpuCoreBlock_t* expected,
    _Out_ uint64_t*               step,
    _Out_ int*                    last)
{
    uintptr_t mapped;
    uint64_t  type;

    // Only the RD and SGI frames are mapped and used, also on a GICv4.
    mapped = Arm64MapDevice(physical, GIC_RD_SIZE);
    if (!mapped) {
        return OS_EOOM;
    }

    // Every frame of one GIC must report the same revision as the distributor.
    if (GicV3ReadArchitecture(mapped) != g_gicV3Architecture) {
        return OS_ENOTSUPPORTED;
    }

    // A redistributor with VLPI frames (GICR_TYPER.VLPIS) takes four frames
    // instead of two. The caller decides whether the extra frames must fit.
    type = __GicRead64(mapped, GICR_TYPER);
    *step = (type & GICR_VLPIS) ? 2 * GIC_RD_SIZE : GIC_RD_SIZE;
    *last = (type & GICR_LAST) != 0;

    // Extended PPIs (GICR_TYPER.PPInum 1 or 2) are accepted. GicV3InitializeCore
    // disables and resets them on their CPU, and nothing enables them again,
    // as the interrupt table has no slots for them. A reserved PPInum value
    // means a layout we do not know, so stop there.
    if (((type >> GICR_PPINUM_SHIFT) & GICR_PPINUM_MASK) > GICR_PPINUM_MAX) {
        ERROR("GICv3 redistributor %llx reports reserved PPInum %u", physical,
            (unsigned int)((type >> GICR_PPINUM_SHIFT) & GICR_PPINUM_MASK));
        return OS_ENOTSUPPORTED;
    }

    if (expected && __AffinityValue(expected->Affinity) != (uint32_t)(type >> 32)) {
        return OS_EINVALPARAMS;
    }

    for (unsigned int i = 0; i < (unsigned int)GetMachine()->Processor.NumberOfCores; i++) {
        ArchCpuCoreBlock_t* core = CpuCorePlatformBlock(GetProcessorCore(i));

        if (__AffinityValue(core->Affinity) != (uint32_t)(type >> 32)) {
            continue;
        }

        if (core->Gic.Redistributor) {
            return OS_EINVALPARAMS;
        }

        core->Gic.RedistributorPhysical = physical;
        core->Gic.Redistributor = mapped;
        break;
    }
    return OS_EOK;
}

oserr_t
GicV3DiscoverRedistributors(void)
{
    const struct Arm64GicDescription* gic = &g_arm64Platform.Gic;
    uint64_t                          remaining;
    uint64_t                          step;
    int                               last;
    oserr_t                           status;

    // The ACPI regions can contain frames for disabled CPUs, and the frames do
    // not have to be in MADT CPU order. Walk each region within its own length
    // and stop early at the frame marked Last. A mapping failure stops boot.
    // The device mappings are never handed out as normal RAM, not even when we
    // fail here.
    for (unsigned int i = 0; i < gic->RegionCount; i++) {
        uint64_t offset = 0;

        do {
            remaining = gic->Regions[i].Length - offset;
            if (remaining < GIC_RD_SIZE) {
                return OS_EINVALPARAMS;
            }

            status = __MatchRedistributor(
                gic->Regions[i].Base + offset,
                NULL,
                &step,
                &last
            );
            if (status != OS_EOK) {
                return status;
            }

            // The walk steps over all frames of this redistributor, so they
            // must all be inside the region, even the unused VLPI frames.
            if (step > remaining) {
                return OS_EINVALPARAMS;
            }
            offset += step;
        } while (!last && offset < gic->Regions[i].Length);
    }

    for (unsigned int i = 0; i < (unsigned int)GetMachine()->Processor.NumberOfCores; i++) {
        ArchCpuCoreBlock_t* core = CpuCorePlatformBlock(GetProcessorCore(i));

        // A GICC entry gives the base of one CPU's redistributor and nothing
        // about its size. There is no walk, so only the two frames the kernel
        // maps matter, and a GICv4 redistributor's VLPI frames are not checked.
        if (!gic->RegionCount) {
            status = __MatchRedistributor(
                core->Gic.RedistributorPhysical,
                core,
                &step,
                &last
            );
            if (status != OS_EOK) {
                return status;
            }
        }

        if (!core->Gic.Redistributor) {
            ERROR("GICv3 has no redistributor for CPU affinity %llx", core->Affinity);
            return OS_ENOENT;
        }

        if ((core->Affinity & 0xff) >= 16) {
            g_gicV3NeedsRangeSelector = 1;
        }
    }
    return OS_EOK;
}

// Reads which extended PPIs a redistributor has. range is empty when it has
// none. __MatchRedistributor has already refused reserved PPInum values, so
// the empty range for them below only keeps a misread from writing registers
// of unknown layout.
static void
__ReadExtendedPpiRange(
    _In_  uintptr_t              rd,
    _Out_ struct __GicLineRange* range)
{
    unsigned int ppiNumber;

    ppiNumber = (unsigned int)(__GicRead64(rd, GICR_TYPER) >> GICR_PPINUM_SHIFT) & GICR_PPINUM_MASK;
    if (ppiNumber > GICR_PPINUM_MAX) {
        ppiNumber = 0;
    }
    range->Registers = &g_extendedPpiRegisters;
    range->First     = GIC_EXTENDED_PPI_BASE;
    range->End       = GIC_EXTENDED_PPI_BASE + ppiNumber * 32;
}

oserr_t
GicV3InitializeCore(void)
{
    ArchCpuCoreBlock_t* core = CpuCorePlatformBlock(CpuCoreCurrent());
    uintptr_t               rd = core->Gic.Redistributor;
    uintptr_t               sgi = rd + GIC_FRAME_SIZE;
    struct __GicLineRange   extendedPpis;
    uint64_t                value;
    uint32_t                control;
    unsigned int            offset;
    oserr_t                 status;

    // Preconditions: The redistributor of the current CPU must already be
    // discovered, and the CPU must not be marked ready for IPIs yet. This is
    // called on every CPU, including secondary CPUs, and only touches registers
    // local to the calling CPU.

    // Check that ID_AA64PFR0.GIC reports the system register interface before
    // touching any ICC register. EL2/EL3 must allow access, as we cannot undo
    // their traps from EL1.
    GIC_READ_SYSTEM(id_aa64pfr0_el1, value);
    if (!((value >> 24) & 0xf)) {
        return OS_ENOTSUPPORTED;
    }

    // Enable the system register interface at EL1 and disable the legacy
    // IRQ/FIQ bypass. Other SRE bits are kept. Read the value back afterwards,
    // since a higher exception level can block the change, and then the ICC
    // registers would not be usable.
    GIC_READ_SYSTEM(icc_sre_el1, value);
    GIC_WRITE_SYSTEM(icc_sre_el1, value | 7);
    GIC_BARRIER();
    GIC_READ_SYSTEM(icc_sre_el1, value);
    if (!(value & 1)) {
        ERROR("GICv3 system-register interface is unavailable at EL1");
        return OS_ENOTSUPPORTED;
    }

    // Disable Group 1 on this CPU interface while we set up the redistributor
    // and priorities. The distributor side is enabled separately in
    // __Initialize, and both must be enabled before any SPI is delivered.
    GIC_WRITE_SYSTEM(icc_igrpen1_el1, 0);
    GIC_BARRIER();

    // To send SGIs to CPUs with Aff0 >= 16, the sending CPU interface must
    // support the range selector (ICC_CTLR_EL1.RSS). The distributor RSS bit
    // is checked in __Initialize, and we need both.
    GIC_READ_SYSTEM(icc_ctlr_el1, value);
    if (g_gicV3NeedsRangeSelector && !(value & ICC_CTLR_RSS)) {
        return OS_ENOTSUPPORTED;
    }

    // With EOImode=0, a write to EOIR1 both drops the running priority and
    // deactivates the interrupt. The common interrupt code only writes EOIR1
    // and never DIR, so we need this mode. Read it back to make sure the CPU
    // interface accepted it.
    GIC_WRITE_SYSTEM(icc_ctlr_el1, value & ~ICC_CTLR_EOIMODE);
    GIC_BARRIER();
    GIC_READ_SYSTEM(icc_ctlr_el1, value);
    if (value & ICC_CTLR_EOIMODE) {
        return OS_ENOTSUPPORTED;
    }

    // The redistributor may still have ProcessorSleep set after reset or from
    // firmware. Clear it to wake up the SGI/PPI frame of this CPU, and then wait
    // for ChildrenAsleep to clear, as the wake up does not happen instantly.
    control = __GicRead32(rd, GICR_WAKER);
    __GicWrite32(rd, GICR_WAKER, control & ~GICR_SLEEP);
    status = GicV3WaitClear(rd, GICR_WAKER, GICR_CHILDREN_ASLEEP);
    if (status != OS_EOK) {
        return status;
    }

    // Disable LPIs (GICR_CTLR.EnableLPIs, bit 0) in case firmware left them on,
    // as they would use tables that firmware set up. Only the boot CPU turns
    // them on again, with the kernel's own tables (GicV3StartLpis). Wait until
    // both EnableLPIs and RWP read as zero before we start on the SGI/PPI
    // registers.
    control = __GicRead32(rd, ARM64_GICD_CTLR);
    __GicWrite32(rd, ARM64_GICD_CTLR, control & ~GICR_ENABLE_LPIS);
    status = GicV3WaitClear(rd, ARM64_GICD_CTLR, GICR_RWP | GICR_ENABLE_LPIS);
    if (status != OS_EOK) {
        return status;
    }

    // SGIs and PPIs are private to this CPU, and their 32 enable bits are in a
    // single register in the SGI frame. Disable all of them before changing
    // anything else, so interrupts left enabled by firmware are not delivered
    // once we enable Group 1. Extended PPIs (IDs 1056-1119) are disabled too,
    // and stay disabled for good: the interrupt table has no slots for them,
    // and __Configure refuses them, so no driver can use them.
    __GicWrite32(sgi, ARM64_GICD_ICENABLER, 0xffffffff);
    __ReadExtendedPpiRange(rd, &extendedPpis);
    GicV3DisableLineRange(sgi, &extendedPpis);

    // Wait for RWP to clear, so the disable has completed before we change the
    // rest of the configuration.
    status = GicV3WaitClear(rd, ARM64_GICD_CTLR, GICR_RWP);
    if (status != OS_EOK) {
        return status;
    }

    // ICC_IAR1_EL1 acknowledges Group 1 interrupts. With security enabled,
    // firmware must already have put our interrupts in Group 1 Non-secure,
    // as EL1 cannot change secure assignments. With DS=1, IGROUPR selects
    // Group 1 directly.
    // Clear the pending and active bits left by firmware. A level-triggered
    // device still asserting its line will become pending again.
    __GicWrite32(sgi, ARM64_GICD_IGROUPR, 0xffffffff);
    __GicWrite32(sgi, ARM64_GICD_ICPENDR, 0xffffffff);
    __GicWrite32(sgi, GIC_ICACTIVER, 0xffffffff);

    // Each word holds four priority bytes. Use the same default priority as the
    // distributor, so private and shared interrupts start out equal until a
    // driver changes a specific line.
    for (offset = 0; offset < 32; offset += 4) {
        __GicWrite32(sgi, ARM64_GICD_IPRIORITYR + offset, ARM64_GIC_DEFAULT_PRIORITIES);
    }

    // Extended PPIs get the same group, no pending or active state, and the
    // default priority. Only the registers for the IDs the redistributor
    // reports are written.
    GicV3ResetLineState(sgi, &extendedPpis);

    // We require the physical timer from GTDT to be level-triggered, so set its
    // PPI up for that here. Other PPIs keep their trigger mode until a driver
    // configures them.
    // ICFGR has two bits per interrupt (16 IDs per word). Clear only the timer's
    // trigger bit. Some implementations fix the trigger mode in hardware, so
    // read it back and fail if the timer cannot be set to level-triggered.
    offset = ARM64_GICD_ICFGR + (g_arm64Platform.TimerInterrupt / 16) * 4;
    control = __GicRead32(sgi, offset);
    control &= ~(2U << ((g_arm64Platform.TimerInterrupt % 16) * 2));
    __GicWrite32(sgi, offset, control);
    if (__GicRead32(sgi, offset) != control) {
        return OS_ENOTSUPPORTED;
    }

    // Enable the SGIs used for software interrupts. PPIs stay disabled here.
    // The timer code enables its PPI after installing the handler, so we cannot
    // receive a timer interrupt before there is a handler for it.
    __GicWrite32(sgi, ARM64_GICD_ISENABLER, ARM64_GIC_SGI_MASK);

    // Let every priority through the CPU interface. BPR1=0 selects the finest
    // Group 1 priority grouping. We do not use priority grouping for nested
    // IRQs, as IRQs stay masked on the CPU while a handler runs.
    GIC_WRITE_SYSTEM(icc_pmr_el1, 0xff);
    GIC_WRITE_SYSTEM(icc_bpr1_el1, 0);
    GIC_BARRIER();

    // Enable Group 1 on this CPU interface last, once the private lines and the
    // EOI mode are set up. IRQs are still only delivered when the distributor
    // has Group 1 enabled and the CPU has IRQs unmasked.
    GIC_WRITE_SYSTEM(icc_igrpen1_el1, 1);
    GIC_BARRIER();
    return OS_EOK;
}

// The LPI tables (lpi/lpi.c) are only built where the interrupt table has
// LPI slots, so builds without slots (RPi) get the stub below instead.
#if INTERRUPT_LPI_SLOT_COUNT > 0
// Tell whether LPIs can be used: the MADT lists an ITS, the distributor
// supports LPIs with enough ID bits for the tables, and the redistributor rd
// supports physical LPIs. Without an ITS nothing can ever raise an LPI, so
// that case is not logged. Any other missing capability is logged in one
// line, as the firmware then lists an ITS that cannot be used. A missing
// capability is not an error, the boot goes on without LPIs.
static bool
__CanUseLpis(
    _In_ uintptr_t rd,
    _In_ uint32_t  distributorType)
{
    unsigned int idBits = ((distributorType >> GICD_IDBITS_SHIFT) & GICD_IDBITS_MASK) + 1;
    uint64_t     redistributorType;

    if (!g_arm64Platform.Gic.ItsCount) {
        return false;
    }

    if (!(distributorType & GICD_LPIS)) {
        DEBUG("GICv3 LPIs stay off: an ITS is listed, but GICD_TYPER %x reports no LPIs", distributorType);
        return false;
    }

    if (idBits < ARM64_GIC_LPI_ID_BITS) {
        DEBUG("GICv3 LPIs stay off: GICD_TYPER %x offers %u ID bits, the LPI tables need %u",
            distributorType, idBits, ARM64_GIC_LPI_ID_BITS);
        return false;
    }

    redistributorType = __GicRead64(rd, GICR_TYPER);
    if (!(redistributorType & GICR_PLPIS)) {
        DEBUG("GICv3 LPIs stay off: the boot CPU's redistributor reports no LPIs (GICR_TYPER %llx)",
            redistributorType);
        return false;
    }
    return true;
}

// Write one LPI base register (GICR_PROPBASER or GICR_PENDBASER, named by
// name) and read it back. keptFields are the fields the GIC must keep as
// written. The cache fields may come back different, as some of them can be
// fixed in hardware. A GIC that answers non-shareable for a table the CPU
// caches does not see the CPU cache, so the table is then given as
// non-cacheable. lpi/lpi.c writes each property byte back to RAM whenever
// the pool is cached, which is what such a GIC needs.
static oserr_t
__WriteLpiBase(
    _In_ uintptr_t    rd,
    _In_ unsigned int offset,
    _In_ const char*  name,
    _In_ uint64_t     value,
    _In_ uint64_t     keptFields)
{
    uint64_t readBack;

    __GicWrite64(rd, offset, value);
    readBack = __GicRead64(rd, offset);
    if ((value & GICR_BASER_SHAREABILITY_MASK) && !(readBack & GICR_BASER_SHAREABILITY_MASK)) {
        value &= ~(GICR_BASER_INNER_CACHE_MASK | GICR_BASER_SHAREABILITY_MASK);
        value |= GICR_BASER_NON_CACHEABLE;
        __GicWrite64(rd, offset, value);
        readBack = __GicRead64(rd, offset);
    }

    if ((readBack & keptFields) != (value & keptFields)) {
        ERROR("GICv3 LPIs stay off: %s reads back %llx after %llx was written", name, readBack, value);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Give the LPI tables to the redistributor rd. EnableLPIs must be clear. The
// GIC is told to reach the tables the way the CPU does: write-back cacheable
// and inner shareable when the pool is cached, else non-cacheable and
// non-shareable.
static oserr_t
__ProgramLpiTables(
    _In_ uintptr_t                       rd,
    _In_ const struct Arm64GicLpiTables* tables)
{
    uint64_t attributes = GICR_BASER_NON_CACHEABLE;
    oserr_t  status;

    if (tables->Cached) {
        attributes = GICR_BASER_WRITE_BACK | GICR_BASER_INNER_SHAREABLE;
    }

    // The property table covers ARM64_GIC_LPI_ID_BITS ID bits, and the
    // address and that size must stay as written.
    status = __WriteLpiBase(
        rd,
        GICR_PROPBASER,
        "GICR_PROPBASER",
        tables->PropertyTable | attributes | (ARM64_GIC_LPI_ID_BITS - 1),
        GICR_PROPBASER_ADDRESS_MASK | GICR_PROPBASER_IDBITS_MASK
    );
    if (status != OS_EOK) {
        return status;
    }

    // The pending table was zeroed, so PTZ is set and the GIC does not read
    // it. PTZ always reads back as 0, so only the address is compared.
    return __WriteLpiBase(
        rd,
        GICR_PENDBASER,
        "GICR_PENDBASER",
        tables->PendingTable | attributes | GICR_PENDBASER_PTZ,
        GICR_PENDBASER_ADDRESS_MASK
    );
}

// Free the LPI tables after a failed step. EnableLPIs is still clear, so the
// GIC does not read them, and the base registers may keep pointing at them.
static void
__DiscardLpiTables(void)
{
    oserr_t status;

    status = Arm64GicLpiDestroyTables();
    if (status != OS_EOK) {
        ERROR("GICv3 LPIs stay off, and their tables could not be freed: %u", status);
    }
}

// Turn LPIs on for the boot CPU's redistributor when the platform supports
// them. Returns how many LPI IDs may have a handler: INTERRUPT_LPI_SLOT_COUNT
// when LPIs are on, else 0. LPIs are optional, so a failed step is logged,
// leaves LPIs off and does not stop the boot.
//
// Preconditions: Called once, on the boot CPU, after GicV3InitializeCore has
// cleared EnableLPIs in its redistributor. Secondary CPUs never call this, so
// their redistributors keep LPIs off.
unsigned int
GicV3StartLpis(
    _In_ ArchCpuCoreBlock_t* core,
    _In_ uint32_t                distributorType)
{
    struct Arm64GicLpiTables tables;
    uintptr_t                rd = core->Gic.Redistributor;
    uint32_t                 control;
    oserr_t                  status;

    if (!__CanUseLpis(rd, distributorType)) {
        return 0;
    }

    // Arm64GicLpiCreateTables logs which allocation failed.
    status = Arm64GicLpiCreateTables(&tables);
    if (status != OS_EOK) {
        return 0;
    }

    status = __ProgramLpiTables(rd, &tables);
    if (status != OS_EOK) {
        __DiscardLpiTables();
        return 0;
    }

    // The table contents and both base registers must be written before the
    // GIC may read the tables. Some GICs cannot turn LPIs on at all, so read
    // EnableLPIs back.
    GIC_BARRIER();
    control = __GicRead32(rd, ARM64_GICD_CTLR);
    __GicWrite32(rd, ARM64_GICD_CTLR, control | GICR_ENABLE_LPIS);
    control = __GicRead32(rd, ARM64_GICD_CTLR);
    if (!(control & GICR_ENABLE_LPIS)) {
        ERROR("GICv3 LPIs stay off: EnableLPIs does not stay set, GICR_CTLR %x", control);
        __DiscardLpiTables();
        return 0;
    }

    // This can only fail if the tables are not in the state that
    // Arm64GicLpiCreateTables left them in. EnableLPIs then stays set and the
    // GIC keeps the tables, so they are not freed. No LPI is mapped to a
    // device, so none can arrive, and reporting no LPIs keeps every LPI ID
    // out of the interrupt table.
    status = Arm64GicLpiMarkTablesInUse();
    if (status != OS_EOK) {
        ERROR("GICv3 LPIs are on in the redistributor, but no LPI is handed out: %u", status);
        return 0;
    }

    DEBUG("GICv3 LPIs on: redistributor=%llx ids=%u-%u", core->Gic.RedistributorPhysical,
        INTERRUPT_LPI_BASE, INTERRUPT_LPI_BASE + INTERRUPT_LPI_SLOT_COUNT - 1);
    return INTERRUPT_LPI_SLOT_COUNT;
}
#else
// RPi builds have no interrupt table slots for LPIs (arch.h), so LPIs stay
// off there.
unsigned int
GicV3StartLpis(
    _In_ ArchCpuCoreBlock_t* core,
    _In_ uint32_t                distributorType)
{
    (void)core;
    (void)distributorType;
    return 0;
}
#endif
