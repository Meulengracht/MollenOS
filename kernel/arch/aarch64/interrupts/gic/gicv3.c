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
 * GICv3 Interrupt Controller (non-secure, physical interrupts)
 *
 * Preconditions: Firmware must allow ICC_* register access at EL1. When security
 * is enabled, firmware must also have put the kernel's interrupts in Group 1
 * Non-secure, as we cannot change the group of secure interrupts from EL1.
 * All register frames are mapped through Arm64MapDevice, so the registers are
 * never mapped as Normal memory as well.
 */

#include <arch/types.h>
#include <arm64/layout.h>
#include "gicv3-internal.h"

// The classic arrays start at ID 0. The redistributor SGI frame uses the
// same offsets for the private IDs 0-31.
static const struct __GicRegisterArrays g_classicRegisters = {
    .IdBase        = 0,
    .Group         = ARM64_GICD_IGROUPR,
    .SetEnable     = ARM64_GICD_ISENABLER,
    .ClearEnable   = ARM64_GICD_ICENABLER,
    .ClearPending  = ARM64_GICD_ICPENDR,
    .ClearActive   = GIC_ICACTIVER,
    .Priority      = ARM64_GICD_IPRIORITYR,
    .Configuration = ARM64_GICD_ICFGR,
    .Router        = GICD_IROUTER
};

static const struct __GicRegisterArrays g_extendedRegisters = {
    .IdBase        = INTERRUPT_EXTENDED_SPI_BASE,
    .Group         = GICD_IGROUPR_E,
    .SetEnable     = GICD_ISENABLER_E,
    .ClearEnable   = GICD_ICENABLER_E,
    .ClearPending  = GICD_ICPENDR_E,
    .ClearActive   = GICD_ICACTIVER_E,
    .Priority      = GICD_IPRIORITYR_E,
    .Configuration = GICD_ICFGR_E,
    .Router        = GICD_IROUTER_E
};

// The two SPI ranges, in the order they are reset.
enum __GicSpiRangeIndex {
    GIC_SPI_RANGE_CLASSIC,
    GIC_SPI_RANGE_EXTENDED,
    GIC_SPI_RANGE_COUNT
};

static uintptr_t             g_distributor;
static struct __GicLineRange g_spiRanges[GIC_SPI_RANGE_COUNT];
int                          g_gicV3NeedsRangeSelector;
uint32_t                     g_gicV3Architecture;

oserr_t
GicV3WaitClear(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint32_t     mask)
{
    struct Arm64Poll wait;
    oserr_t          status;

    // We cannot use the scheduler for timeouts this early, so the time limit
    // comes from the CPU counter (poll.h). One second is plenty of time
    // for a register update to finish.
    status = Arm64PollStart(&wait);
    if (status != OS_EOK) {
        return status;
    }

    while (__GicRead32(base, offset) & mask) {
        if (Arm64PollExpired(&wait)) {
            ERROR("GICv3 timeout: base=%llx register=%x mask=%x", (uint64_t)base, offset, mask);
            return OS_EUNKNOWN;
        }
    }
    return OS_EOK;
}

uint32_t
GicV3ReadArchitecture(
    _In_ uintptr_t frame)
{
    uint32_t architecture = __GicRead32(frame, GIC_PIDR2) & GIC_PIDR2_ARCH_MASK;

    if (architecture != GIC_PIDR2_ARCH_GICV3 && architecture != GIC_PIDR2_ARCH_GICV4) {
        return 0;
    }
    return architecture;
}

unsigned int
GicV3ArrayRegister(
    _In_ const struct __GicRegisterArrays* registers,
    _In_ unsigned int                      base,
    _In_ unsigned int                      line,
    _In_ unsigned int                      idsPerRegister)
{
    return base + ((line - registers->IdBase) / idsPerRegister) * 4;
}

void
GicV3DisableLineRange(
    _In_ uintptr_t                    frame,
    _In_ const struct __GicLineRange* range)
{
    const struct __GicRegisterArrays* registers = range->Registers;
    unsigned int                      line;

    // ICENABLER has one write-1-to-disable bit per ID, so each write disables
    // 32 lines without a read/modify/write. Ranges start and end on a 32-ID
    // boundary.
    for (line = range->First; line < range->End; line += 32) {
        __GicWrite32(frame, GicV3ArrayRegister(registers, registers->ClearEnable, line, 32), 0xffffffff);
    }
}

void
GicV3ResetLineState(
    _In_ uintptr_t                    frame,
    _In_ const struct __GicLineRange* range)
{
    const struct __GicRegisterArrays* registers = range->Registers;
    unsigned int                      line;

    // Group 1 is acknowledged through IAR1/EOIR1. These registers have one bit
    // per ID. With security enabled, firmware must have assigned our devices
    // to Group 1 Non-secure already, as EL1 cannot change secure assignments.
    // Clear stale pending and active bits too. A level-triggered device still
    // asserting its line becomes pending again, but stays disabled until a
    // driver configures it.
    for (line = range->First; line < range->End; line += 32) {
        __GicWrite32(frame, GicV3ArrayRegister(registers, registers->Group, line, 32), 0xffffffff);
        __GicWrite32(frame, GicV3ArrayRegister(registers, registers->ClearPending, line, 32), 0xffffffff);
        __GicWrite32(frame, GicV3ArrayRegister(registers, registers->ClearActive, line, 32), 0xffffffff);
    }

    // Priorities are one byte per ID, so each word sets four lines to 0xa0. A
    // lower value means a higher priority, and 0xa0 is let through by the 0xff
    // priority mask on the CPU interface. Overwrite whatever priorities firmware
    // set, so all device interrupts start out with the same priority.
    for (line = range->First; line < range->End; line += 4) {
        __GicWrite32(frame, GicV3ArrayRegister(registers, registers->Priority, line, 4),
            ARM64_GIC_DEFAULT_PRIORITIES);
    }
}

static void
__ReadSpiRanges(
    _In_ uint32_t type)
{
    unsigned int classicEnd;
    unsigned int extendedCount = 0;

    // TYPER.ITLinesNumber[4:0] is the number of 32-ID blocks minus one,
    // including the private IDs 0-31. The result is the upper limit of IDs,
    // and says nothing about how many devices are connected. IDs 1020-1023
    // are special values returned on acknowledge, so cap the count below them,
    // even when TYPER covers 1024 IDs.
    classicEnd = ((type & 31) + 1) * 32;
    if (classicEnd > ARM64_GIC_SPECIAL_ID_BASE) {
        classicEnd = ARM64_GIC_SPECIAL_ID_BASE;
    }

    // Extended SPIs only exist when TYPER.ESPI is set. Firmware may have left
    // some of them enabled, so all of them are reset like the classic SPIs.
    if (type & GICD_ESPI) {
        extendedCount = (((type >> GICD_ESPI_RANGE_SHIFT) & GICD_ESPI_RANGE_MASK) + 1) * 32;
    }

    g_spiRanges[GIC_SPI_RANGE_CLASSIC] = (struct __GicLineRange) {
        .Registers = &g_classicRegisters,
        .First     = ARM64_GIC_SPI_BASE,
        .End       = classicEnd
    };
    g_spiRanges[GIC_SPI_RANGE_EXTENDED] = (struct __GicLineRange) {
        .Registers = &g_extendedRegisters,
        .First     = INTERRUPT_EXTENDED_SPI_BASE,
        .End       = INTERRUPT_EXTENDED_SPI_BASE + extendedCount
    };
}

// Returns the SPI range that holds line, or NULL if no range does.
static const struct __GicLineRange*
__FindSpiRange(
    _In_ unsigned int line)
{
    unsigned int range;

    for (range = 0; range < GIC_SPI_RANGE_COUNT; range++) {
        if (line >= g_spiRanges[range].First && line < g_spiRanges[range].End) {
            return &g_spiRanges[range];
        }
    }
    return NULL;
}

// Give every line in an SPI range its default state. The lines must already be
// disabled, see GicV3DisableLineRange.
static void
__ResetSpiRange(
    _In_ const struct __GicLineRange* range,
    _In_ uint64_t                     affinity)
{
    const struct __GicRegisterArrays* registers = range->Registers;
    unsigned int                      line;

    // Group 1, no pending or active state and the default priority, as for
    // every other line.
    GicV3ResetLineState(g_distributor, range);

    // ICFGR has two bits per ID, so 16 lines per word. Zero means
    // level-triggered. This is only the default, __Configure sets the trigger
    // mode a device needs when its line is configured.
    for (line = range->First; line < range->End; line += 16) {
        __GicWrite32(g_distributor, GicV3ArrayRegister(registers, registers->Configuration, line, 16), 0);
    }

    // Route all SPIs to the boot CPU, as the secondary CPUs have not set up their
    // CPU interfaces yet. IROUTER has one 64-bit entry per ID, hence the 8-byte
    // stride. The affinity uses the same layout as MPIDR (Aff3 at [39:32]), and
    // IRM=0 means the interrupt goes to exactly that CPU.
    for (line = range->First; line < range->End; line++) {
        __GicWrite64(g_distributor, registers->Router + (line - registers->IdBase) * 8, affinity);
    }
}

static oserr_t
__Initialize(
    _Out_ struct Arm64GicInterruptCounts* counts)
{
    uint32_t     type;
    uint32_t     control;
    uint32_t     groupEnable;
    unsigned int range;
    unsigned int lpiCount;
    uint64_t     affinity = CpuCorePlatformBlock(CpuCoreCurrent())->Affinity;
    oserr_t      status;

    // Preconditions: Called once on the boot CPU with IRQs masked, before any
    // secondary CPUs are started. The distributor holds the shared peripheral
    // interrupt (SPI) state for the whole machine, so running this again on
    // another CPU would reset interrupts that are already in use. The private
    // interrupt state of each CPU is set up by GicV3InitializeCore.

    // The distributor is a single 64 KiB register frame. It must be mapped as
    // Device memory, so accesses go straight to the controller without any
    // caching or speculative reads. The frame also holds the extended SPI
    // registers. The last of them, IROUTER<n>E for ID 5119, ends at 0xa000.
    g_distributor = Arm64MapDevice(g_arm64Platform.Gic.Distributor, GIC_FRAME_SIZE);
    if (!g_distributor) {
        return OS_EOOM;
    }

    // Make sure the hardware agrees with firmware that this GIC has the GICv3
    // interface (a GICv3 or GICv4) before writing any registers. Other
    // revisions may need a different setup sequence. The redistributors are
    // checked against this revision.
    g_gicV3Architecture = GicV3ReadArchitecture(g_distributor);
    if (!g_gicV3Architecture) {
        return OS_ENOTSUPPORTED;
    }

    // Read how many SPIs the distributor has in each range.
    type = __GicRead32(g_distributor, ARM64_GICD_TYPER);
    __ReadSpiRanges(type);

    // Find the redistributor frame of each CPU by matching affinities, as the
    // frames can be in a different order than the CPU list. This also checks
    // that every CPU has a frame, so we catch missing hardware before any
    // secondary CPUs are started.
    status = GicV3DiscoverRedistributors();
    if (status != OS_EOK) {
        return status;
    }

    // An SGI request has a 16-bit target list, so CPUs with Aff0 >= 16 can only
    // be reached through the Range Selector field. That needs RSS support in
    // the distributor (checked here) and in the sending CPU interface (checked
    // in GicV3InitializeCore).
    if (g_gicV3NeedsRangeSelector && !(type & GICD_RSS)) {
        return OS_ENOTSUPPORTED;
    }

    // Disable Group 1 while changing routing and resetting SPIs. Keep DS and
    // the other control bits, as the security setup must stay unchanged.
    // DS=1 (security disabled): Clear Group 1's enable bit (1). Leave Group 0's
    //   enable bit (0) as is.
    // DS=0 (non-secure view): Bits 0 and 1 enable Group 1 without and with
    //   affinity routing. Clear both.
    control = __GicRead32(g_distributor, ARM64_GICD_CTLR);
    groupEnable = (control & GICD_DS) ? 2 : 3;
    control &= ~groupEnable;
    __GicWrite32(g_distributor, ARM64_GICD_CTLR, control);

    // The distributor can still be busy with the write after the MMIO access
    // returns, and a barrier on the CPU does not wait for that. Wait for RWP
    // (Register Write Pending) to clear before we touch ARE.
    status = GicV3WaitClear(g_distributor, ARM64_GICD_CTLR, GICD_RWP);
    if (status != OS_EOK) {
        return status;
    }

    // With DS=1, ARE must not be changed while Group 0 is enabled, so firmware
    // must have disabled Group 0 if it gives us a GIC with ARE clear. If ARE is
    // already set, nothing changes and Group 0 can stay enabled. We do not
    // disable Group 0 ourselves just to make this work.
    if ((control & GICD_DS) && (control & 1) && !(control & GICD_ARE)) {
        return OS_ENOTSUPPORTED;
    }

    // Enable affinity routing (ARE), so SPIs are routed by CPU affinity through
    // IROUTER instead of the legacy 8-CPU target masks. Read it back after, as
    // the IROUTER values we write later have no effect with ARE clear.
    control |= GICD_ARE;
    __GicWrite32(g_distributor, ARM64_GICD_CTLR, control);
    status = GicV3WaitClear(g_distributor, ARM64_GICD_CTLR, GICD_RWP);
    if (status != OS_EOK || !(__GicRead32(g_distributor, ARM64_GICD_CTLR) & GICD_ARE)) {
        return OS_ENOTSUPPORTED;
    }

    // IDs 0-15 are SGIs and 16-31 are PPIs. With affinity routing their state
    // is kept in each redistributor, so only the SPI ranges are reset here.
    // Disable every SPI first, and wait for the disables to complete before
    // changing the rest of the configuration. Disabling Group 1 above did not
    // clear the enable bit of each line.
    for (range = 0; range < GIC_SPI_RANGE_COUNT; range++) {
        GicV3DisableLineRange(g_distributor, &g_spiRanges[range]);
    }
    status = GicV3WaitClear(g_distributor, ARM64_GICD_CTLR, GICD_RWP);
    if (status != OS_EOK) {
        return status;
    }
    for (range = 0; range < GIC_SPI_RANGE_COUNT; range++) {
        __ResetSpiRange(&g_spiRanges[range], affinity);
    }

    // Before the boot CPU can receive interrupts, its redistributor must be
    // woken up, its SGIs/PPIs set up and its ICC interface configured. Do that
    // before Group 1 is enabled on the distributor again. Secondary CPUs only
    // run this part when they start.
    status = GicV3InitializeCore();
    if (status != OS_EOK) {
        return status;
    }

    // Only the boot CPU receives LPIs, as it receives every SPI. Its
    // redistributor gets the LPI tables now that GicV3InitializeCore has turned
    // firmware's LPIs off.
    lpiCount = GicV3StartLpis(CpuCorePlatformBlock(CpuCoreCurrent()), type);

    // Enable Group 1 on the distributor once all earlier writes are complete.
    // The SPI lines stay disabled until drivers configure them, and IRQ masking
    // on the CPU is still up to the caller.
    GIC_BARRIER();
    __GicWrite32(g_distributor, ARM64_GICD_CTLR, control | groupEnable);
    status = GicV3WaitClear(g_distributor, ARM64_GICD_CTLR, GICD_RWP);
    if (status != OS_EOK) {
        return status;
    }

    // Only report the number of IDs once all setup has succeeded. The common
    // interrupt code uses these counts to decide which IDs may have a handler
    // and rejects the others. A build may support fewer extended SPIs than the
    // hardware has (INTERRUPT_EXTENDED_SPI_MAX_COUNT). The rest were still
    // reset above, so they stay disabled.
    counts->InterruptCount = g_spiRanges[GIC_SPI_RANGE_CLASSIC].End;
    counts->ExtendedCount  = g_spiRanges[GIC_SPI_RANGE_EXTENDED].End - INTERRUPT_EXTENDED_SPI_BASE;
    if (counts->ExtendedCount > INTERRUPT_EXTENDED_SPI_MAX_COUNT) {
        counts->ExtendedCount = INTERRUPT_EXTENDED_SPI_MAX_COUNT;
    }
    counts->LpiCount = lpiCount;

    // The kernel records a GICv4 as a GICv3, so state here what the hardware
    // reports: its architecture revision and the IDs in both SPI ranges.
    DEBUG("GIC distributor=%llx architecture=GICv%u ids=%u extended-spis=%u",
        g_arm64Platform.Gic.Distributor, g_gicV3Architecture >> GIC_PIDR2_ARCH_SHIFT,
        g_spiRanges[GIC_SPI_RANGE_CLASSIC].End,
        g_spiRanges[GIC_SPI_RANGE_EXTENDED].End - INTERRUPT_EXTENDED_SPI_BASE);
    return OS_EOK;
}

/**
 * @brief Where the registers of one interrupt line are.
 * Registers is the register set that holds the line's bits. LineFrame is the
 * mapped frame with those per-line registers. ControlFrame is the mapped frame
 * whose control register reports pending writes, with WritePending as the bit
 * to wait on.
 */
struct __GicLineRegisters {
    const struct __GicRegisterArrays* Registers;
    uintptr_t                         LineFrame;
    uintptr_t                         ControlFrame;
    uint32_t                          WritePending;
};

// Fill location with where the registers of line are. Returns OS_EINVALPARAMS
// for an SPI that no range of this distributor holds.
static oserr_t
__FindLineRegisters(
    _In_  unsigned int               line,
    _Out_ struct __GicLineRegisters* location)
{
    uintptr_t                    rd;
    const struct __GicLineRange* range;

    // SGIs and PPIs (IDs below 32) are private to each CPU. They live in the
    // SGI frame of the calling CPU's redistributor, which uses the classic
    // register offsets, and the redistributor control register reports its
    // pending writes.
    if (line < ARM64_GIC_SPI_BASE) {
        rd = CpuCorePlatformBlock(CpuCoreCurrent())->Gic.Redistributor;
        location->Registers    = &g_classicRegisters;
        location->LineFrame    = rd + GIC_FRAME_SIZE;
        location->ControlFrame = rd;
        location->WritePending = GICR_RWP;
        return OS_EOK;
    }

    // SPIs are shared and live in the distributor, in the register set of
    // their range. Extended SPIs count from ID 4096 in their own set.
    range = __FindSpiRange(line);
    if (range == NULL) {
        return OS_EINVALPARAMS;
    }
    location->Registers    = range->Registers;
    location->LineFrame    = g_distributor;
    location->ControlFrame = g_distributor;
    location->WritePending = GICD_RWP;
    return OS_EOK;
}

static oserr_t
__Configure(
    _In_ const InterruptControllerResource_t* interrupt,
    _In_ int                                  enable)
{
    struct __GicLineRegisters location;
    unsigned int              line = interrupt->Line;
    uint32_t                  lineMask;
    unsigned int              shift;
    unsigned int              offset;
    uint32_t                  configuration;
    oserr_t                   status;

    status = __FindLineRegisters(line, &location);
    if (status != OS_EOK) {
        return status;
    }
    lineMask = 1U << ((line - location.Registers->IdBase) % 32);
    shift = ((line - location.Registers->IdBase) % 16) * 2;

    __GicWrite32(
        location.LineFrame,
        GicV3ArrayRegister(location.Registers, location.Registers->ClearEnable, line, 32),
        lineMask
    );

    // A DSB does not wait for the controller. Wait for RWP, so we know the
    // disable has completed.
    status = GicV3WaitClear(location.ControlFrame, ARM64_GICD_CTLR, location.WritePending);
    if (status != OS_EOK) {
        return status;
    }

    offset = GicV3ArrayRegister(location.Registers, location.Registers->Configuration, line, 16);
    configuration = __GicRead32(location.LineFrame, offset) & ~(3U << shift);
    if (!(interrupt->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE)) {
        configuration |= 2U << shift;
    }

    __GicWrite32(location.LineFrame, offset, configuration);
    if ((__GicRead32(location.LineFrame, offset) & (3U << shift)) != (configuration & (3U << shift))) {
        return OS_ENOTSUPPORTED;
    }

    if (enable) {
        GIC_BARRIER();
        __GicWrite32(
            location.LineFrame,
            GicV3ArrayRegister(location.Registers, location.Registers->SetEnable, line, 32),
            lineMask
        );
    }

    GIC_BARRIER();
    return OS_EOK;
}

// Clears the enable bit of one SPI and waits for RWP, so the distributor
// forwards the line no more when this returns. A pending request stays
// pending. This is Linux's gic_mask_irq. Only SPIs are masked, as a private
// line lives in the redistributor of the CPU that calls.
static oserr_t
__Mask(
    _In_ unsigned int line)
{
    struct __GicLineRegisters location;
    oserr_t                   status;

    if (line < ARM64_GIC_SPI_BASE) {
        return OS_EINVALPARAMS;
    }

    status = __FindLineRegisters(line, &location);
    if (status != OS_EOK) {
        return status;
    }

    __GicWrite32(
        location.LineFrame,
        GicV3ArrayRegister(location.Registers, location.Registers->ClearEnable, line, 32),
        1U << ((line - location.Registers->IdBase) % 32)
    );
    return GicV3WaitClear(location.ControlFrame, ARM64_GICD_CTLR, location.WritePending);
}

// Sets the enable bit of one SPI again. ISENABLER has one write-1 bit per
// line, so no other line changes. Linux's gic_unmask_irq does not wait for
// RWP either.
static oserr_t
__Unmask(
    _In_ unsigned int line)
{
    struct __GicLineRegisters location;
    oserr_t                   status;

    if (line < ARM64_GIC_SPI_BASE) {
        return OS_EINVALPARAMS;
    }

    status = __FindLineRegisters(line, &location);
    if (status != OS_EOK) {
        return status;
    }

    GIC_BARRIER();
    __GicWrite32(
        location.LineFrame,
        GicV3ArrayRegister(location.Registers, location.Registers->SetEnable, line, 32),
        1U << ((line - location.Registers->IdBase) % 32)
    );
    GIC_BARRIER();
    return OS_EOK;
}

static void
__EnablePrivate(
    _In_ unsigned int line)
{
    uintptr_t rd = CpuCorePlatformBlock(CpuCoreCurrent())->Gic.Redistributor;

    __GicWrite32(rd + GIC_FRAME_SIZE, ARM64_GICD_ISENABLER, 1U << line);
    GIC_BARRIER();
}

static uint32_t
__Acknowledge(void)
{
    uint64_t token;

    GIC_READ_SYSTEM(icc_iar1_el1, token);
    GIC_BARRIER();
    return (uint32_t)token;
}

static uint32_t
__Decode(
    _In_ uint32_t token)
{
    return token;
}

static void
__Complete(
    _In_ uint32_t token)
{
    // The caller has already issued a DSB for any device writes. With EOImode=0
    // this write drops the running priority and deactivates the interrupt.
    GIC_WRITE_SYSTEM(icc_eoir1_el1, token);
    GIC_BARRIER();
}

static oserr_t
__Send(
    _In_ ArchCpuCoreBlock_t* core,
    _In_ unsigned int            line)
{
    uint64_t affinity = core->Affinity;
    uint64_t value;

    // TargetList covers the low 4 bits of Aff0, and RS holds the upper 4 bits.
    // RS is only non-zero when both the distributor and the sending CPU support
    // RSS, which is checked during setup. The caller has already issued a
    // barrier for any shared data before sending.
    value = ((affinity >> 32) & 0xff) << 48;
    value |= ((affinity >> 16) & 0xff) << 32;
    value |= ((affinity >> 8) & 0xff) << 16;
    value |= ((affinity & 0xff) >> 4) << 44;
    value |= (uint64_t)line << 24;
    value |= 1ULL << (affinity & 15);
    GIC_WRITE_SYSTEM(icc_sgi1r_el1, value);
    GIC_BARRIER();
    return OS_EOK;
}

const struct Arm64GicOperations g_arm64GicV3 = {
    .Initialize = __Initialize,
    .InitializeCore = GicV3InitializeCore,
    .Configure = __Configure,
    .Mask = __Mask,
    .Unmask = __Unmask,
    .EnablePrivate = __EnablePrivate,
    .Acknowledge = __Acknowledge,
    .Decode = __Decode,
    .Complete = __Complete,
    .Send = __Send
};
