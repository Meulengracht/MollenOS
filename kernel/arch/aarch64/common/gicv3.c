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

#include <component/cpu.h>
#include <debug.h>
#include <machine.h>
#include "private.h"
#include "device.h"
#include "gic.h"
#include "gicv3-lpi.h"
#include "gicv3-registers.h"

#define GIC_FRAME_SIZE       0x10000U
#define GIC_RD_SIZE          (2U * GIC_FRAME_SIZE)
#define GIC_PIDR2            0xffe8U

// GIC_PIDR2.ArchRev[7:4] is the architecture revision of a GIC register frame:
// 3 for GICv3, and 4 for GICv4 and GICv4.1. A GICv4 is driven through its
// GICv3 interface only. Virtual LPIs are never used, the VLPI frames are never
// mapped, and GICR_VPROPBASER and GICR_VPENDBASER are never written.
#define GIC_PIDR2_ARCH_MASK  0xf0U
#define GIC_PIDR2_ARCH_SHIFT 4U
#define GIC_PIDR2_ARCH_GICV3 0x30U
#define GIC_PIDR2_ARCH_GICV4 0x40U
#define GICD_IROUTER         0x6000U
#define GICD_RWP             (1U << 31)
#define GICD_RSS             (1U << 26)
#define GICD_DS              (1U << 6)
#define GICD_ARE             (1U << 4)
#define GICR_TYPER           0x8U
#define GICR_WAKER           0x14U
#define GICR_ENABLE_LPIS     (1U << 0)
#define GICR_RWP             (1U << 3)
#define GICR_SLEEP           (1U << 1)
#define GICR_CHILDREN_ASLEEP (1U << 2)
#define GICR_LAST            (1ULL << 4)
#define GICR_VLPIS           (1ULL << 1)
#define ICC_CTLR_RSS         (1ULL << 18)
#define ICC_CTLR_EOIMODE     (1ULL << 1)
#define GIC_ICACTIVER        0x380U

// GICR_TYPER.PPInum [31:27] says whether a redistributor has extended PPIs:
// 0 for none, 1 for IDs 1056-1087 and 2 for IDs 1056-1119. Other values are
// reserved. Extended PPIs continue the private register arrays of the SGI
// frame: bit 32 onwards of each one-bit array (the second and third 32-bit
// register) and byte 32 onwards of the priority array.
#define GICR_PPINUM_SHIFT     27U
#define GICR_PPINUM_MASK      0x1fU
#define GICR_PPINUM_MAX       2U
#define GIC_EXTENDED_PPI_BASE 1056U

// GICD_TYPER.ESPI (bit 8) says the extended SPI range exists. ESPI_range
// [31:27] then gives its size as 32 * (ESPI_range + 1) IDs, from ID 4096.
#define GICD_ESPI             (1U << 8)
#define GICD_ESPI_RANGE_SHIFT 27U
#define GICD_ESPI_RANGE_MASK  0x1fU

// Extended SPIs have their own copy of each distributor register array. The
// first register of each array covers ID 4096, and they use the same bit and
// byte layout as the classic arrays.
#define GICD_IGROUPR_E       0x1000U
#define GICD_ISENABLER_E     0x1200U
#define GICD_ICENABLER_E     0x1400U
#define GICD_ICPENDR_E       0x1800U
#define GICD_ICACTIVER_E     0x1c00U
#define GICD_IPRIORITYR_E    0x2000U
#define GICD_ICFGR_E         0x3000U
#define GICD_IROUTER_E       0x8000U

// __Initialize maps one 64 KiB distributor frame. The highest extended
// register, IROUTER<n>E for ID 5119, ends at 0x8000 + 1024 * 8 = 0xa000.
_Static_assert(GICD_IROUTER_E + (GICD_ESPI_RANGE_MASK + 1) * 32 * 8 <= GIC_FRAME_SIZE,
    "Extended SPI registers must fit in the mapped distributor frame");

// GICD_TYPER.LPIS (bit 17) says the GIC supports LPIs. IDbits [23:19] is the
// number of interrupt ID bits the GIC supports, minus one.
#define GICD_LPIS         (1U << 17)
#define GICD_IDBITS_SHIFT 19U
#define GICD_IDBITS_MASK  0x1fU

// GICR_TYPER.PLPIS (bit 0) says a redistributor supports physical LPIs.
#define GICR_PLPIS (1ULL << 0)

// GICR_CTLR.EnableLPIs (GICR_ENABLE_LPIS above) turns LPIs on for one
// redistributor. While it is set, the GIC may hold on to what the two base
// registers below say, so they are only written while it is clear.
// GICR_PROPBASER and GICR_PENDBASER give a redistributor its LPI property
// table and pending table (see gicv3-lpi.h), and say how the GIC reaches
// them:
//   IDbits [4:0], GICR_PROPBASER only: the number of interrupt ID bits the
//     property table covers, minus one.
//   InnerCache [9:7]: how the GIC caches the table. 1 is non-cacheable, and
//     7 is write-back with read and write allocation.
//   Shareability [11:10]: 0 is non-shareable and 1 inner shareable. Inner
//     shareable means the GIC sees what the CPU has in its cache. A GIC that
//     cannot do that answers 0 when it is read back.
//   Physical_Address: bits [51:12] of GICR_PROPBASER, [51:16] of
//     GICR_PENDBASER. The tables are 4 KiB and 64 KiB aligned.
//   OuterCache [58:56]: 0 means the same as InnerCache. The kernel always
//     writes 0.
//   PTZ [62], GICR_PENDBASER only: the pending table is all zero, so the GIC
//     does not have to read it. The bit always reads back as 0.
#define GICR_PROPBASER                0x70U
#define GICR_PENDBASER                0x78U
#define GICR_PROPBASER_IDBITS_MASK    0x1fULL
#define GICR_PROPBASER_ADDRESS_MASK   0x000ffffffffff000ULL
#define GICR_PENDBASER_ADDRESS_MASK   0x000fffffffff0000ULL
#define GICR_PENDBASER_PTZ            (1ULL << 62)
#define GICR_BASER_INNER_CACHE_SHIFT  7U
#define GICR_BASER_INNER_CACHE_MASK   (7ULL << GICR_BASER_INNER_CACHE_SHIFT)
#define GICR_BASER_NON_CACHEABLE      (1ULL << GICR_BASER_INNER_CACHE_SHIFT)
#define GICR_BASER_WRITE_BACK         (7ULL << GICR_BASER_INNER_CACHE_SHIFT)
#define GICR_BASER_SHAREABILITY_SHIFT 10U
#define GICR_BASER_SHAREABILITY_MASK  (3ULL << GICR_BASER_SHAREABILITY_SHIFT)
#define GICR_BASER_INNER_SHAREABLE    (1ULL << GICR_BASER_SHAREABILITY_SHIFT)

/**
 * @brief The register arrays of one set of interrupt lines.
 * Each field is the offset of the first register of an array. That first
 * register covers the ID in IdBase. Each 32-bit register then covers 32
 * (one bit each), 16 (two bits each) or 4 (one byte each) IDs, and IROUTER
 * has one 64-bit register per ID. SPIs use the distributor frame. Extended
 * PPIs use the SGI frame of their CPU's redistributor, and have no
 * Configuration or Router array that the kernel uses (both are 0).
 */
struct __GicRegisterArrays {
    unsigned int IdBase;
    unsigned int Group;
    unsigned int SetEnable;
    unsigned int ClearEnable;
    unsigned int ClearPending;
    unsigned int ClearActive;
    unsigned int Priority;
    unsigned int Configuration;
    unsigned int Router;
};

/**
 * @brief The lines a GIC supports in one ID range.
 * IDs First up to (not including) End exist in hardware and use Registers.
 * End equals First when the range is empty.
 */
struct __GicLineRange {
    const struct __GicRegisterArrays* Registers;
    unsigned int                      First;
    unsigned int                      End;
};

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

// The two SPI ranges, in the order they are reset.
enum __GicSpiRangeIndex {
    GIC_SPI_RANGE_CLASSIC,
    GIC_SPI_RANGE_EXTENDED,
    GIC_SPI_RANGE_COUNT
};

static uintptr_t            g_distributor;
static struct __GicLineRange g_spiRanges[GIC_SPI_RANGE_COUNT];
static int                  g_needsRangeSelector;
static uint32_t             g_architecture;

static oserr_t
__WaitClear(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint32_t     mask)
{
    uint64_t start;
    uint64_t now;
    uint64_t frequency;

    // We cannot use the scheduler for timeouts this early, so poll the physical
    // counter instead. It works before the GIC is set up and keeps counting with
    // IRQs masked. The subtraction below also works if the counter wraps, and
    // one second is plenty of time for a register update to finish.
    GIC_READ_SYSTEM(cntfrq_el0, frequency);
    if (!frequency) {
        return OS_ENOTSUPPORTED;
    }

    GIC_READ_SYSTEM(cntpct_el0, start);
    while (__GicRead32(base, offset) & mask) {
        GIC_READ_SYSTEM(cntpct_el0, now);
        if (now - start >= frequency) {
            ERROR("GICv3 timeout: base=%llx register=%x mask=%x", (uint64_t)base, offset, mask);
            return OS_EUNKNOWN;
        }
        GIC_RELAX();
    }
    return OS_EOK;
}

static uint32_t
__AffinityValue(
    _In_ uint64_t affinity)
{
    // MPIDR has Aff3 at [39:32] with a gap at [31:24]. GICR_TYPER puts Aff3
    // right above Aff2, so move it down to [31:24] to compare the two.
    return (uint32_t)(affinity & 0xffffff) | (uint32_t)((affinity >> 8) & 0xff000000);
}

// Reads the architecture revision of a mapped distributor or redistributor
// frame. Returns GIC_PIDR2_ARCH_GICV3 or GIC_PIDR2_ARCH_GICV4, or 0 for any
// revision this driver does not support.
static uint32_t
__ReadArchitecture(
    _In_ uintptr_t frame)
{
    uint32_t architecture = __GicRead32(frame, GIC_PIDR2) & GIC_PIDR2_ARCH_MASK;

    if (architecture != GIC_PIDR2_ARCH_GICV3 && architecture != GIC_PIDR2_ARCH_GICV4) {
        return 0;
    }
    return architecture;
}

static oserr_t
__MatchRedistributor(
    _In_  uint64_t                physical,
    _In_  PlatformCpuCoreBlock_t* expected,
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
    if (__ReadArchitecture(mapped) != g_architecture) {
        return OS_ENOTSUPPORTED;
    }

    // A redistributor with VLPI frames (GICR_TYPER.VLPIS) takes four frames
    // instead of two. The caller decides whether the extra frames must fit.
    type = __GicRead64(mapped, GICR_TYPER);
    *step = (type & GICR_VLPIS) ? 2 * GIC_RD_SIZE : GIC_RD_SIZE;
    *last = (type & GICR_LAST) != 0;

    // Extended PPIs (GICR_TYPER.PPInum 1 or 2) are accepted. __InitializeCore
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
        PlatformCpuCoreBlock_t* core = CpuCorePlatformBlock(GetProcessorCore(i));
        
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

static oserr_t
__DiscoverRedistributors(void)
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
        PlatformCpuCoreBlock_t* core = CpuCorePlatformBlock(GetProcessorCore(i));
        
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
            g_needsRangeSelector = 1;
        }
    }
    return OS_EOK;
}

// Byte offset of the register that holds line, in the register array that
// starts at offset base. Each 32-bit register covers idsPerRegister IDs.
static unsigned int
__ArrayRegister(
    _In_ const struct __GicRegisterArrays* registers,
    _In_ unsigned int                      base,
    _In_ unsigned int                      line,
    _In_ unsigned int                      idsPerRegister)
{
    return base + ((line - registers->IdBase) / idsPerRegister) * 4;
}

// Disable every line of a range. frame is the mapped frame that holds the
// range's register arrays: the distributor for SPIs, or a CPU's SGI frame for
// extended PPIs. The caller waits for RWP afterwards.
static void
__DisableLineRange(
    _In_ uintptr_t                    frame,
    _In_ const struct __GicLineRange* range)
{
    const struct __GicRegisterArrays* registers = range->Registers;
    unsigned int                      line;

    // ICENABLER has one write-1-to-disable bit per ID, so each write disables
    // 32 lines without a read/modify/write. Ranges start and end on a 32-ID
    // boundary.
    for (line = range->First; line < range->End; line += 32) {
        __GicWrite32(frame, __ArrayRegister(registers, registers->ClearEnable, line, 32), 0xffffffff);
    }
}

// Put every line of a range in Group 1, clear its pending and active state
// and give it the default priority. frame is as for __DisableLineRange, and
// the lines must already be disabled.
static void
__ResetLineState(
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
        __GicWrite32(frame, __ArrayRegister(registers, registers->Group, line, 32), 0xffffffff);
        __GicWrite32(frame, __ArrayRegister(registers, registers->ClearPending, line, 32), 0xffffffff);
        __GicWrite32(frame, __ArrayRegister(registers, registers->ClearActive, line, 32), 0xffffffff);
    }

    // Priorities are one byte per ID, so each word sets four lines to 0xa0. A
    // lower value means a higher priority, and 0xa0 is let through by the 0xff
    // priority mask on the CPU interface. Overwrite whatever priorities firmware
    // set, so all device interrupts start out with the same priority.
    for (line = range->First; line < range->End; line += 4) {
        __GicWrite32(frame, __ArrayRegister(registers, registers->Priority, line, 4),
            ARM64_GIC_DEFAULT_PRIORITIES);
    }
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

static oserr_t
__InitializeCore(void)
{
    PlatformCpuCoreBlock_t* core = CpuCorePlatformBlock(CpuCoreCurrent());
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
    if (g_needsRangeSelector && !(value & ICC_CTLR_RSS)) {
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
    status = __WaitClear(rd, GICR_WAKER, GICR_CHILDREN_ASLEEP);
    if (status != OS_EOK) {
        return status;
    }

    // Disable LPIs (GICR_CTLR.EnableLPIs, bit 0) in case firmware left them on,
    // as they would use tables that firmware set up. Only the boot CPU turns
    // them on again, with the kernel's own tables (__StartLpis). Wait until
    // both EnableLPIs and RWP read as zero before we start on the SGI/PPI
    // registers.
    control = __GicRead32(rd, ARM64_GICD_CTLR);
    __GicWrite32(rd, ARM64_GICD_CTLR, control & ~GICR_ENABLE_LPIS);
    status = __WaitClear(rd, ARM64_GICD_CTLR, GICR_RWP | GICR_ENABLE_LPIS);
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
    __DisableLineRange(sgi, &extendedPpis);

    // Wait for RWP to clear, so the disable has completed before we change the
    // rest of the configuration.
    status = __WaitClear(rd, ARM64_GICD_CTLR, GICR_RWP);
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
    __ResetLineState(sgi, &extendedPpis);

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
// disabled, see __DisableLineRange.
static void
__ResetSpiRange(
    _In_ const struct __GicLineRange* range,
    _In_ uint64_t                     affinity)
{
    const struct __GicRegisterArrays* registers = range->Registers;
    unsigned int                      line;

    // Group 1, no pending or active state and the default priority, as for
    // every other line.
    __ResetLineState(g_distributor, range);

    // ICFGR has two bits per ID, so 16 lines per word. Zero means
    // level-triggered. This is only the default, __Configure sets the trigger
    // mode a device needs when its line is configured.
    for (line = range->First; line < range->End; line += 16) {
        __GicWrite32(g_distributor, __ArrayRegister(registers, registers->Configuration, line, 16), 0);
    }

    // Route all SPIs to the boot CPU, as the secondary CPUs have not set up their
    // CPU interfaces yet. IROUTER has one 64-bit entry per ID, hence the 8-byte
    // stride. The affinity uses the same layout as MPIDR (Aff3 at [39:32]), and
    // IRM=0 means the interrupt goes to exactly that CPU.
    for (line = range->First; line < range->End; line++) {
        __GicWrite64(g_distributor, registers->Router + (line - registers->IdBase) * 8, affinity);
    }
}

// The LPI tables (gicv3-lpi.c) are only built where the interrupt table has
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
// non-cacheable. gicv3-lpi.c writes each property byte back to RAM whenever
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
// Preconditions: Called once, on the boot CPU, after __InitializeCore has
// cleared EnableLPIs in its redistributor. Secondary CPUs never call this, so
// their redistributors keep LPIs off.
static unsigned int
__StartLpis(
    _In_ PlatformCpuCoreBlock_t* core,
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
static unsigned int
__StartLpis(
    _In_ PlatformCpuCoreBlock_t* core,
    _In_ uint32_t                distributorType)
{
    (void)core;
    (void)distributorType;
    return 0;
}
#endif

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
    // interrupt state of each CPU is set up by __InitializeCore.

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
    g_architecture = __ReadArchitecture(g_distributor);
    if (!g_architecture) {
        return OS_ENOTSUPPORTED;
    }

    // Read how many SPIs the distributor has in each range.
    type = __GicRead32(g_distributor, ARM64_GICD_TYPER);
    __ReadSpiRanges(type);

    // Find the redistributor frame of each CPU by matching affinities, as the
    // frames can be in a different order than the CPU list. This also checks
    // that every CPU has a frame, so we catch missing hardware before any
    // secondary CPUs are started.
    status = __DiscoverRedistributors();
    if (status != OS_EOK) {
        return status;
    }

    // An SGI request has a 16-bit target list, so CPUs with Aff0 >= 16 can only
    // be reached through the Range Selector field. That needs RSS support in
    // the distributor (checked here) and in the sending CPU interface (checked
    // in __InitializeCore).
    if (g_needsRangeSelector && !(type & GICD_RSS)) {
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
    status = __WaitClear(g_distributor, ARM64_GICD_CTLR, GICD_RWP);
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
    status = __WaitClear(g_distributor, ARM64_GICD_CTLR, GICD_RWP);
    if (status != OS_EOK || !(__GicRead32(g_distributor, ARM64_GICD_CTLR) & GICD_ARE)) {
        return OS_ENOTSUPPORTED;
    }

    // IDs 0-15 are SGIs and 16-31 are PPIs. With affinity routing their state
    // is kept in each redistributor, so only the SPI ranges are reset here.
    // Disable every SPI first, and wait for the disables to complete before
    // changing the rest of the configuration. Disabling Group 1 above did not
    // clear the enable bit of each line.
    for (range = 0; range < GIC_SPI_RANGE_COUNT; range++) {
        __DisableLineRange(g_distributor, &g_spiRanges[range]);
    }
    status = __WaitClear(g_distributor, ARM64_GICD_CTLR, GICD_RWP);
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
    status = __InitializeCore();
    if (status != OS_EOK) {
        return status;
    }

    // Only the boot CPU receives LPIs, as it receives every SPI. Its
    // redistributor gets the LPI tables now that __InitializeCore has turned
    // firmware's LPIs off. No LPI is mapped to a device yet, so none can
    // arrive.
    lpiCount = __StartLpis(CpuCorePlatformBlock(CpuCoreCurrent()), type);

    // Enable Group 1 on the distributor once all earlier writes are complete.
    // The SPI lines stay disabled until drivers configure them, and IRQ masking
    // on the CPU is still up to the caller.
    GIC_BARRIER();
    __GicWrite32(g_distributor, ARM64_GICD_CTLR, control | groupEnable);
    status = __WaitClear(g_distributor, ARM64_GICD_CTLR, GICD_RWP);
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
        g_arm64Platform.Gic.Distributor, g_architecture >> GIC_PIDR2_ARCH_SHIFT,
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
        __ArrayRegister(location.Registers, location.Registers->ClearEnable, line, 32),
        lineMask
    );
    
    // A DSB does not wait for the controller. Wait for RWP, so we know the
    // disable has completed.
    status = __WaitClear(location.ControlFrame, ARM64_GICD_CTLR, location.WritePending);
    if (status != OS_EOK) {
        return status;
    }

    offset = __ArrayRegister(location.Registers, location.Registers->Configuration, line, 16);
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
            __ArrayRegister(location.Registers, location.Registers->SetEnable, line, 32),
            lineMask
        );
    }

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
    _In_ PlatformCpuCoreBlock_t* core,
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
    .InitializeCore = __InitializeCore,
    .Configure = __Configure,
    .EnablePrivate = __EnablePrivate,
    .Acknowledge = __Acknowledge,
    .Decode = __Decode,
    .Complete = __Complete,
    .Send = __Send
};
