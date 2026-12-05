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
 * The clock owner of the RP1 clock block ("raspberrypi,rp1-clocks").
 *
 * The firmware resets RP1 before the kernel starts (unless enable_rp1_uart=1,
 * which only VALI_RPI5_EARLY_SERIAL builds set, and those never start the RP1
 * host). After that reset clk_uart is stopped, and the Ethernet clocks have
 * no source selected. This owner sets them up for the devices that name
 * them, and puts every register back when the last such device stops.
 *
 * The owner knows five clocks of the block:
 * - clk_sys (12) and the phase output of the SYS PLL (6). The firmware runs
 *   both, and nothing is switched for them. Acquiring clk_sys checks that
 *   the SYS PLL is set up as its rate of 200 MHz needs.
 * - clk_uart (15), started from the crystal with a divider of 1. All six
 *   UARTs share it, so it is counted: the first UART starts it and the last
 *   one restores it.
 * - clk_eth (16), started from the 125 MHz secondary output of the SYS PLL.
 * - clk_eth_tsu (29), started from the crystal.
 *
 * Starting a clock is a list of register steps (steps.h). Each clock keeps
 * its own steps with the values they replaced. When a start fails part way
 * and the registers cannot be restored either, the clock keeps its saved
 * values, and the next start or the removal of the owner restores them first.
 *
 * Every callback runs with the dependency lock held, which protects all of
 * this state. The register block is mapped when the first clock needs it and
 * stays mapped until the owner is removed.
 */

//#define __TRACE

#include <bus/rp1/bus.h>
#include <bus/rp1/clocks.h>
#include <bus/rp1/registers.h>
#include <bus/rp1/steps.h>
#include <ddk/utils.h>
#include <dependency/owners.h>
#include <fdt/reader.h>
#include <firmware/bindings/dependencies.h>
#include <stdlib.h>
#include <string.h>

// One fixed clock reference (a 4-byte phandle) is the only input of the
// clock controller node: the crystal.
#define RP1_CLOCKS_INPUT_LENGTH 4U

// The most steps one clock takes: clk_uart, see __ClockPlanUart.
#define RP1_CLOCK_MAX_STEPS     4U

// The clocks this owner knows, as indexes into Rp1Clocks.Clocks.
enum Rp1ClockSlot {
    Rp1ClockSys,
    Rp1ClockSysPhase,
    Rp1ClockUart,
    Rp1ClockEthernet,
    Rp1ClockTimestamp,
    Rp1ClockCount
};

/**
 * @brief One clock of the block. Id is the number a device tree reference
 * carries. Users counts the tokens handed out for it. Steps holds the
 * StepCount register changes that start the clock, and Changed counts the
 * steps from the start whose saved values still have to be written back.
 * Changed is not zero while the clock is started, and also after a start
 * that failed and could not be undone. Control is the offset of the clock's
 * control register, set together with the steps.
 */
struct Rp1Clock {
    uint32_t               Id;
    uint32_t               Users;
    struct Rp1RegisterStep Steps[RP1_CLOCK_MAX_STEPS];
    uint32_t               StepCount;
    uint32_t               Changed;
    uint32_t               Control;
};

/**
 * @brief Owner state of one clock block. Block is the firmware description
 * of the block, kept by the RP1 bus. Io maps its register range once Mapped
 * is set. UartRate is the clk_uart rate in Hz, valid while clk_uart has
 * users.
 */
struct Rp1Clocks {
    const struct FdtTree*      Tree;
    const struct FdtRp1Device* Block;
    DeviceIo_t                 Io;
    int                        Mapped;
    uint64_t                   UartRate;
    struct Rp1Clock            Clocks[Rp1ClockCount];
};

// Reads the rate of the crystal, the only input of the clock block. The
// block must name exactly one fixed clock.
static oserr_t
__ClocksInputRate(
    _In_  const struct Rp1Clocks* clocks,
    _Out_ uint32_t*               rate)
{
    const struct FdtResources* controller;
    struct FdtResources        oscillator;
    oserr_t                    status;

    controller = FdtTreeNode(clocks->Tree, clocks->Block->NodeOffset);
    if (controller == NULL) {
        ERROR("__ClocksInputRate: clock controller %u is not in the device tree", clocks->Block->NodeOffset);
        return OS_ENOENT;
    }

    if (controller->ClocksLength != RP1_CLOCKS_INPUT_LENGTH) {
        WARNING("__ClocksInputRate: clock controller %u input list is %u bytes, one reference (%u bytes) "
            "is supported", controller->NodeOffset, controller->ClocksLength, RP1_CLOCKS_INPUT_LENGTH);
        return OS_ENOTSUPPORTED;
    }

    status = FdtFindResources(clocks->Tree, FdtReadBe32(controller->Clocks), &oscillator);
    if (status != OS_EOK) {
        ERROR("__ClocksInputRate: clock controller %u input 0x%x could not be found (%u)",
            controller->NodeOffset, FdtReadBe32(controller->Clocks), status);
        return status;
    }

    status = FdtFixedClockRate(&oscillator.View, rate);
    if (status != OS_EOK) {
        WARNING("__ClocksInputRate: clock controller %u input %u is not a fixed clock (%u)",
            controller->NodeOffset, oscillator.NodeOffset, status);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Checks that the crystal runs at 50 MHz. The SYS PLL setup and the divider
// of clk_eth_tsu depend on that rate.
static oserr_t
__ClocksRequireCrystal(
    _In_ const struct Rp1Clocks* clocks)
{
    uint32_t rate;
    oserr_t  status;

    status = __ClocksInputRate(clocks, &rate);
    if (status != OS_EOK) {
        return status;
    }

    if (rate != RP1_XOSC_RATE_HZ) {
        WARNING("__ClocksRequireCrystal: clock controller %u input runs at %u Hz, %u Hz is supported",
            clocks->Block->NodeOffset, rate, RP1_XOSC_RATE_HZ);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Checks the SYS PLL and clk_sys as the firmware left them. Changes nothing.
static oserr_t
__ClocksCheckSys(
    _In_ struct Rp1Clocks* clocks)
{
    DeviceIo_t* io = &clocks->Io;
    uint32_t    value;
    uint32_t    primary;

    // Firmware must have set up the shared 1 GHz SYS PLL and its 125 MHz
    // secondary output. Check both before a device relies on them, since
    // changing this PLL would also change clocks used by other children.
    // Each register is read once, in the order below.
    value = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_CS, 4);
    if ((value & (RP1_PLL_CS_LOCK | RP1_PLL_CS_REFDIV_MASK)) != (RP1_PLL_CS_LOCK | RP1_PLL_REFDIV_ONE)) {
        WARNING("__ClocksCheckSys: SYS PLL CS is 0x%x, a locked PLL with REFDIV 1 is required", value);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_PWR, 4);
    if ((value & (RP1_PLL_PWR_PD | RP1_PLL_PWR_POSTDIVPD | RP1_PLL_PWR_VCOPD)) != 0) {
        WARNING("__ClocksCheckSys: SYS PLL PWR is 0x%x, the PLL, VCO or output dividers are powered down", value);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_FBDIV_INT, 4);
    if (value != RP1_PLL_SYS_FBDIV_1GHZ) {
        WARNING("__ClocksCheckSys: SYS PLL FBDIV_INT is %u, %u (1 GHz) is required",
            value, RP1_PLL_SYS_FBDIV_1GHZ);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_FBDIV_FRAC, 4);
    if (value != RP1_PLL_SYS_FBDIV_FRAC_NONE) {
        WARNING("__ClocksCheckSys: SYS PLL FBDIV_FRAC is 0x%x, no fraction is supported", value);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_SEC, 4);
    if ((value & (RP1_PLL_SEC_RST | RP1_PLL_SEC_DIV_MASK)) != RP1_PLL_SYS_SEC_DIV_125MHZ) {
        WARNING("__ClocksCheckSys: SYS PLL SEC is 0x%x, a running 125 MHz secondary output is required", value);
        return OS_ENOTSUPPORTED;
    }

    primary = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_PRIM, 4);
    if (((primary >> RP1_PLL_PRIM_POSTDIV1_SHIFT) & RP1_PLL_PRIM_POSTDIV_MASK) *
            ((primary >> RP1_PLL_PRIM_POSTDIV2_SHIFT) & RP1_PLL_PRIM_POSTDIV_MASK) != RP1_PLL_SYS_PRIM_DIVIDER) {
        WARNING("__ClocksCheckSys: SYS PLL PRIM is 0x%x, the output dividers must divide by %u",
            primary, RP1_PLL_SYS_PRIM_DIVIDER);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_CLK_SYS_CTRL, 4);
    if ((value & RP1_CLK_CTRL_SRC_MASK) != RP1_CLK_SYS_SRC_PLL_SYS) {
        WARNING("__ClocksCheckSys: clk_sys CTRL is 0x%x, clk_sys must run from the SYS PLL", value);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_CLK_SYS_DIV_INT, 4);
    if (value != RP1_CLK_DIV_INT_ONE) {
        WARNING("__ClocksCheckSys: clk_sys DIV_INT is %u, an undivided clock is required", value);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static void
__ClockAddStep(
    _InOut_ struct Rp1Clocks* clocks,
    _InOut_ struct Rp1Clock*  clock,
    _In_    uint32_t          offset,
    _In_    uint32_t          clear,
    _In_    uint32_t          set)
{
    // RP1_CLOCK_MAX_STEPS covers the longest plan, so the list cannot fill up.
    clock->Steps[clock->StepCount++] = (struct Rp1RegisterStep) {
        .Io = &clocks->Io,
        .Offset = offset,
        .Clear = clear,
        .Set = set
    };
}

// Plans the clk_uart steps. The clock stops before its input changes, because
// the auxiliary input switch is not glitch-free, and starts again last.
static void
__ClockPlanUart(
    _InOut_ struct Rp1Clocks* clocks,
    _InOut_ struct Rp1Clock*  clock)
{
    __ClockAddStep(clocks, clock, RP1_CLK_UART_CTRL, RP1_CLK_CTRL_ENABLE, 0);
    __ClockAddStep(clocks, clock, RP1_CLK_UART_CTRL, RP1_CLK_CTRL_AUXSRC_MASK, RP1_CLK_UART_AUXSRC_XOSC);
    __ClockAddStep(clocks, clock, RP1_CLK_UART_DIV_INT, RP1_CLK_UART_DIV_INT_MASK, RP1_CLK_DIV_INT_ONE);
    __ClockAddStep(clocks, clock, RP1_CLK_UART_CTRL, 0, RP1_CLK_CTRL_ENABLE);
    clock->Control = RP1_CLK_UART_CTRL;
}

// Plans the steps of clk_eth or clk_eth_tsu: an undivided clock from
// auxiliary input zero, which is the SYS PLL secondary output for clk_eth
// and the crystal for clk_eth_tsu. The divider register is written whole.
static void
__ClockPlanEthernet(
    _InOut_ struct Rp1Clocks* clocks,
    _InOut_ struct Rp1Clock*  clock,
    _In_    uint32_t          divider,
    _In_    uint32_t          control)
{
    __ClockAddStep(clocks, clock, divider, UINT32_MAX, RP1_CLK_DIV_INT_ONE);
    __ClockAddStep(clocks, clock, control, RP1_CLK_CTRL_AUXSRC_MASK, RP1_CLK_CTRL_ENABLE);
    clock->Control = control;
}

// Checks what one clock needs and plans its steps. Maps the register block
// when the clock reads or writes registers. Changes no register.
static oserr_t
__ClockPlan(
    _InOut_ struct Rp1Clocks* clocks,
    _InOut_ struct Rp1Clock*  clock)
{
    uint32_t rate;
    oserr_t  status;

    clock->StepCount = 0;
    switch ((enum Rp1ClockSlot)(clock - &clocks->Clocks[0])) {
        // The firmware runs the phase output whenever RP1 runs.
        case Rp1ClockSysPhase:
            return OS_EOK;

        case Rp1ClockSys:
            status = __ClocksRequireCrystal(clocks);
            if (status != OS_EOK) {
                return status;
            }

            status = Rp1BlockMap(&clocks->Io, &clocks->Mapped, clocks->Block, RP1_CLOCKS_RANGE,
                RP1_CLOCKS_MINIMUM_LENGTH);
            if (status != OS_EOK) {
                return status;
            }
            return __ClocksCheckSys(clocks);

        case Rp1ClockUart:
            status = __ClocksInputRate(clocks, &rate);
            if (status != OS_EOK) {
                return status;
            }

            // clk_uart runs from the crystal with a divider of 1, so its rate
            // is the crystal rate. Linux never runs it faster than 100 MHz.
            if (rate == 0 || rate > RP1_CLK_UART_MAX_RATE_HZ) {
                WARNING("__ClockPlan: clock controller %u input runs at %u Hz, 1 to %u Hz is supported",
                    clocks->Block->NodeOffset, rate, RP1_CLK_UART_MAX_RATE_HZ);
                return OS_ENOTSUPPORTED;
            }

            status = Rp1BlockMap(&clocks->Io, &clocks->Mapped, clocks->Block, RP1_CLOCKS_RANGE,
                RP1_CLOCKS_UART_MINIMUM_LENGTH);
            if (status != OS_EOK) {
                return status;
            }
            clocks->UartRate = rate;
            __ClockPlanUart(clocks, clock);
            return OS_EOK;

        case Rp1ClockEthernet:
            status = Rp1BlockMap(&clocks->Io, &clocks->Mapped, clocks->Block, RP1_CLOCKS_RANGE,
                RP1_CLOCKS_MINIMUM_LENGTH);
            if (status != OS_EOK) {
                return status;
            }

            // clk_eth runs from the SYS PLL. A device that holds clk_sys has
            // had that PLL checked already. Otherwise it is checked now.
            if (clocks->Clocks[Rp1ClockSys].Users == 0) {
                status = __ClocksRequireCrystal(clocks);
                if (status != OS_EOK) {
                    return status;
                }

                status = __ClocksCheckSys(clocks);
                if (status != OS_EOK) {
                    return status;
                }
            }
            __ClockPlanEthernet(clocks, clock, RP1_CLK_ETH_DIV_INT, RP1_CLK_ETH_CTRL);
            return OS_EOK;

        case Rp1ClockTimestamp:
            status = __ClocksRequireCrystal(clocks);
            if (status != OS_EOK) {
                return status;
            }

            status = Rp1BlockMap(&clocks->Io, &clocks->Mapped, clocks->Block, RP1_CLOCKS_RANGE,
                RP1_CLOCKS_MINIMUM_LENGTH);
            if (status != OS_EOK) {
                return status;
            }
            __ClockPlanEthernet(clocks, clock, RP1_CLK_ETH_TSU_DIV_INT, RP1_CLK_ETH_TSU_CTRL);
            return OS_EOK;

        default:
            ERROR("__ClockPlan: clock %u has no plan", clock->Id);
            return OS_ENOTSUPPORTED;
    }
}

// Logs whether RP1 reports a clock as running after its steps were written.
// RP1 sets the ENABLED bit of the control register by itself once the clock
// runs, and that needs a running input. A clock that was started and stays
// without the bit has a stopped input, for example a PLL output that the
// firmware left off. The device behind such a clock does not work, so this
// is logged as a warning, with the register value for the diagnosis.
static void
__ClockLogStarted(
    _In_ struct Rp1Clocks*      clocks,
    _In_ const struct Rp1Clock* clock)
{
    uint32_t control;

    // clk_sys and the phase output have no steps. Nothing was started.
    if (clock->StepCount == 0) {
        return;
    }

    control = (uint32_t)DeviceIoRead(&clocks->Io, clock->Control, 4);
    if (!(control & RP1_CLK_CTRL_ENABLED)) {
        WARNING("RP1: clock %u was started but is not reported as running, control register 0x%x. "
            "Its input may be stopped", clock->Id, control);
        return;
    }
    NOTICE("RP1: clock %u runs, control register 0x%x", clock->Id, control);
}

// Starts a clock for its first user. A start that failed earlier and could
// not be undone is undone first. When a step fails, the steps before it are
// restored. If that fails as well, its error is returned, since the
// registers must be restored before anything else, and the error of the
// failed step is logged here so it is not lost.
static oserr_t
__ClockStart(
    _InOut_ struct Rp1Clocks* clocks,
    _InOut_ struct Rp1Clock*  clock)
{
    oserr_t status;
    oserr_t cleanup;

    status = Rp1StepsRestore(&clock->Steps[0], &clock->Changed);
    if (status != OS_EOK) {
        ERROR("__ClockStart: clock %u is still half set up from an earlier start (%u)", clock->Id, status);
        return status;
    }

    status = __ClockPlan(clocks, clock);
    if (status != OS_EOK) {
        return status;
    }

    status = Rp1StepsApply(&clock->Steps[0], clock->StepCount, &clock->Changed);
    if (status != OS_EOK) {
        cleanup = Rp1StepsRestore(&clock->Steps[0], &clock->Changed);
        if (cleanup != OS_EOK) {
            ERROR("__ClockStart: clock %u setup failed (%u), and undoing it failed (%u)",
                clock->Id, status, cleanup);
            return cleanup;
        }
        return status;
    }

    __ClockLogStarted(clocks, clock);
    return OS_EOK;
}

static struct Rp1Clock*
__ClockFind(
    _In_ struct Rp1Clocks*                   clocks,
    _In_ const struct FdtPlatformDependency* dependency)
{
    if (dependency->Kind != FdtPlatformClock || dependency->ArgumentCount != 1) {
        return NULL;
    }

    for (uint32_t i = 0; i < Rp1ClockCount; i++) {
        if (clocks->Clocks[i].Id == dependency->Arguments[0]) {
            return &clocks->Clocks[i];
        }
    }
    return NULL;
}

static oserr_t
__ClocksAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct Rp1Clocks* clocks = context;
    struct Rp1Clock*  clock;
    oserr_t           status;

    clock = __ClockFind(clocks, dependency);
    if (clock == NULL) {
        WARNING("__ClocksAcquire: clock controller %u clock %u is not supported (%u arguments)",
            clocks->Block->NodeOffset, dependency->ArgumentCount != 0 ? dependency->Arguments[0] : 0,
            dependency->ArgumentCount);
        return OS_ENOTSUPPORTED;
    }

    if (clock->Users == UINT32_MAX) {
        ERROR("__ClocksAcquire: clock %u has too many users", clock->Id);
        return OS_EOVERFLOW;
    }

    // Only the first user starts the clock. Later users share it.
    if (clock->Users == 0) {
        status = __ClockStart(clocks, clock);
        if (status != OS_EOK) {
            return status;
        }
    }

    clock->Users++;
    *token = clock;
    return OS_EOK;
}

static oserr_t
__ClocksRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct Rp1Clock* clock = token;
    oserr_t          status;

    _CRT_UNUSED(context);

    // The last user puts the registers back as the first one found them. On
    // failure the token stays, and a later release continues the restore.
    if (clock->Users == 1) {
        status = Rp1StepsRestore(&clock->Steps[0], &clock->Changed);
        if (status != OS_EOK) {
            ERROR("__ClocksRelease: clock %u could not be restored (%u)", clock->Id, status);
            return status;
        }
    }
    clock->Users--;
    return OS_EOK;
}

// Answers the rates deviced knows: clk_uart runs at the crystal rate and
// clk_sys at 200 MHz, as __ClocksCheckSys confirmed. The other clocks have
// no rate known here.
static oserr_t
__ClocksRate(
    _In_  void*     context,
    _In_  void*     token,
    _Out_ uint64_t* rate)
{
    struct Rp1Clocks* clocks = context;
    struct Rp1Clock*  clock = token;

    if (clock == &clocks->Clocks[Rp1ClockUart]) {
        *rate = clocks->UartRate;
        return OS_EOK;
    }

    if (clock == &clocks->Clocks[Rp1ClockSys]) {
        *rate = RP1_CLK_SYS_RATE_HZ;
        return OS_EOK;
    }

    TRACE("__ClocksRate: clock %u has no known rate", clock->Id);
    return OS_ENOTSUPPORTED;
}

static const struct DmDependencyOperations g_rp1ClockOperations = {
    .Acquire = __ClocksAcquire,
    .Release = __ClocksRelease,
    .ClockRate = __ClocksRate
};

oserr_t
Rp1ClocksRegister(
    _InOut_ struct Rp1Bus* bus)
{
    struct Rp1Clocks* clocks;
    struct Rp1Child*  child;
    oserr_t           status;

    for (child = bus->Children; child != NULL; child = child->Next) {
        if (FdtStringListContains(child->Firmware.Compatible, child->Firmware.CompatibleLength,
                "raspberrypi,rp1-clocks")) {
            break;
        }
    }

    if (child == NULL) {
        TRACE("Rp1ClocksRegister: the bus has no clock block");
        return OS_EOK;
    }

    clocks = calloc(1, sizeof(struct Rp1Clocks));
    if (clocks == NULL) {
        ERROR("Rp1ClocksRegister: clock owner of node %u could not be allocated (%u)",
            child->Firmware.NodeOffset, OS_EOOM);
        return OS_EOOM;
    }

    clocks->Tree = bus->Host->Tree;
    clocks->Block = &child->Firmware;
    clocks->Clocks[Rp1ClockSys].Id = RP1_CLOCK_ID_SYS;
    clocks->Clocks[Rp1ClockSysPhase].Id = RP1_CLOCK_ID_SYS_PHASE;
    clocks->Clocks[Rp1ClockUart].Id = RP1_CLOCK_ID_UART;
    clocks->Clocks[Rp1ClockEthernet].Id = RP1_CLOCK_ID_ETH;
    clocks->Clocks[Rp1ClockTimestamp].Id = RP1_CLOCK_ID_ETH_TSU;

    DmDependencyLock();
    status = DmDependencyRegister(child->Firmware.NodeOffset, &g_rp1ClockOperations, clocks);
    DmDependencyUnlock();

    // A node has one owner. When the clock block has one already, that owner
    // serves the devices of this bus as well, and nothing is registered here.
    if (status == OS_EEXISTS) {
        WARNING("Rp1ClocksRegister: clock block node %u has an owner already, it is used as it is",
            child->Firmware.NodeOffset);
        free(clocks);
        return OS_EOK;
    }

    if (status != OS_EOK) {
        ERROR("Rp1ClocksRegister: clock owner of node %u could not be registered (%u)",
            child->Firmware.NodeOffset, status);
        free(clocks);
        return status;
    }

    bus->Clocks = clocks;
    return OS_EOK;
}

// Checks that no clock is held, restores what a failed start left behind and
// unregisters the owner. Call with the dependency lock held.
static oserr_t
__ClocksUnregister(
    _InOut_ struct Rp1Clocks* clocks)
{
    struct Rp1Clock* clock;
    oserr_t          status;

    for (uint32_t i = 0; i < Rp1ClockCount; i++) {
        if (clocks->Clocks[i].Users != 0) {
            WARNING("__ClocksUnregister: clock %u still has %u users (%u)",
                clocks->Clocks[i].Id, clocks->Clocks[i].Users, OS_EBUSY);
            return OS_EBUSY;
        }
    }

    for (uint32_t i = 0; i < Rp1ClockCount; i++) {
        clock = &clocks->Clocks[i];
        status = Rp1StepsRestore(&clock->Steps[0], &clock->Changed);
        if (status != OS_EOK) {
            ERROR("__ClocksUnregister: clock %u could not be restored (%u)", clock->Id, status);
            return status;
        }
    }

    // OS_ENOENT means an earlier call unregistered the owner and then failed
    // to release the mapping. That call is being repeated.
    status = DmDependencyUnregister(clocks->Block->NodeOffset);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("__ClocksUnregister: clock owner of node %u could not be unregistered (%u)",
            clocks->Block->NodeOffset, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
Rp1ClocksRemove(
    _InOut_ struct Rp1Bus* bus)
{
    struct Rp1Clocks* clocks = bus->Clocks;
    oserr_t           status;

    if (clocks == NULL) {
        return OS_EOK;
    }

    DmDependencyLock();
    status = __ClocksUnregister(clocks);
    DmDependencyUnlock();
    if (status != OS_EOK) {
        return status;
    }

    // The restore above still needed the mapping, so it goes last.
    status = Rp1BlockUnmap(&clocks->Io, &clocks->Mapped);
    if (status != OS_EOK) {
        return status;
    }

    free(clocks);
    bus->Clocks = NULL;
    return OS_EOK;
}
