/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The clock block of RP1 ("raspberrypi,rp1-clocks"): the clock table, the
 * setup checks and the register work for the clock contract. Carried over
 * from deviced's clock owner (services/deviced/bus/rp1/clocks.c).
 *
 * The firmware resets RP1 before the kernel starts. After that reset
 * clk_uart is stopped and the Ethernet clocks have no input selected. The
 * SYS PLL and clk_sys run. The driver serves five clocks, one table row
 * each, with the numbers of Linux's include/dt-bindings/clock/rp1.h:
 *
 * | Clock | Name           | Kind      | Runs from                            |
 * | ----- | -------------- | --------- | ------------------------------------ |
 * | 6     | pll_sys_pri_ph | read only | SYS PLL primary output / 2 (100 MHz) |
 * | 12    | clk_sys        | read only | SYS PLL primary output (200 MHz)     |
 * | 15    | clk_uart       | switched  | crystal, divider 1 (50 MHz)          |
 * | 16    | clk_eth        | switched  | SYS PLL secondary output (125 MHz)   |
 * | 29    | clk_eth_tsu    | switched  | crystal, divider 1 (50 MHz)          |
 *
 * Rates are fixed. The setup checks (Rp1ClocksCheck) read the SYS PLL once
 * and compute the rate of each source from it. A source that is not set up
 * as expected gets no rate, and the rows that run from it are refused.
 * "assigned-clock-rates" of the node must agree with the rate of a row, or
 * that row is refused as well. The other rows are served.
 *
 * Starting a switched clock is four register steps (steps.h): clear ENABLE
 * (stop), write AUXSRC (switch the input), write DIV_INT (set the divider),
 * set ENABLE (start). The input is switched only while the clock is stopped,
 * because switching the input of a running clock can put a short faulty
 * pulse on its output. Each step saves the value it found, and stopping the
 * clock writes those values back in reverse order. CTRL and DIV_INT end with
 * exactly the values the driver found before the start.
 *
 * deviced counts the users of each clock (dependency/controller/clock-owner.c).
 * It asks get_enabled for the first user, sends set_enabled(true) only for a
 * clock that is not running, and sends set_enabled(false) after the last user
 * only for a clock it started. So the driver does not count. Requests outside
 * that pattern are answered this way:
 * - set_enabled(true) for a clock this driver started already: OS_EOK, and
 *   nothing is written. A second start would replace the saved values with
 *   the driver's own.
 * - set_enabled(false) for a clock this driver did not start: OS_EOK, and
 *   nothing is written. The clock stays as the firmware left it.
 * - set_enabled(true) or (false) for a read-only row: OS_EOK, and nothing is
 *   written. These clocks are never stopped, because every RP1 block uses
 *   them. Starting a read-only row whose source failed the setup checks is
 *   refused like any other row that cannot be served.
 * - A start or stop whose register steps could not all be undone leaves the
 *   clock in Rp1ClockRestorePending. The next start or stop of that clock,
 *   or the teardown, writes the found values back first.
 *
 * A clock that runs, but not from the input and divider of its row, is
 * reported as stopped. deviced then starts it, which puts it on the row's
 * input. After the RP1 reset no clock of the table is found in such a state.
 *
 * Nothing here calls deviced, keeps a lock or allocates memory. The caller
 * serializes all calls for one block.
 */

#include <ddk/utils.h>
#include <string.h>

#include "clocks.h"
#include "registers.h"

static const Rp1ClockDescription_t g_clockTable[RP1_CLOCK_ROWS] = {
    {
        .Clock = RP1_CLOCK_SYS_PHASE,
        .Name = "pll_sys_pri_ph",
        .Kind = Rp1ClockReadOnly,
        .Source = Rp1SourceSysPllPrimary,
        .SourceDivider = RP1_PLL_SYS_PHASE_DIVIDER
    },
    {
        .Clock = RP1_CLOCK_SYS,
        .Name = "clk_sys",
        .Kind = Rp1ClockReadOnly,
        .Source = Rp1SourceSystemClock,
        .SourceDivider = 1
    },
    {
        .Clock = RP1_CLOCK_UART,
        .Name = "clk_uart",
        .Kind = Rp1ClockSwitched,
        .Source = Rp1SourceCrystal,
        .SourceDivider = RP1_CLK_DIV_INT_ONE,
        .Control = RP1_CLK_UART_CTRL,
        .Divider = RP1_CLK_UART_DIV_INT,
        .DividerMask = RP1_CLK_UART_DIV_INT_MASK,
        .AuxSource = RP1_CLK_UART_AUXSRC_XOSC
    },
    {
        .Clock = RP1_CLOCK_ETH,
        .Name = "clk_eth",
        .Kind = Rp1ClockSwitched,
        .Source = Rp1SourceSysPllSecondary,
        .SourceDivider = RP1_CLK_DIV_INT_ONE,
        .Control = RP1_CLK_ETH_CTRL,
        .Divider = RP1_CLK_ETH_DIV_INT,
        .DividerMask = RP1_CLK_ETH_DIV_INT_MASK,
        .AuxSource = RP1_CLK_ETH_AUXSRC_PLL_SEC
    },
    {
        .Clock = RP1_CLOCK_ETH_TSU,
        .Name = "clk_eth_tsu",
        .Kind = Rp1ClockSwitched,
        .Source = Rp1SourceCrystal,
        .SourceDivider = RP1_CLK_DIV_INT_ONE,
        .Control = RP1_CLK_ETH_TSU_CTRL,
        .Divider = RP1_CLK_ETH_TSU_DIV_INT,
        .DividerMask = RP1_CLK_ETH_DIV_INT_MASK,
        .AuxSource = RP1_CLK_ETH_TSU_AUXSRC_XOSC
    }
};

// Size of one device tree cell, and of one "assigned-clocks" entry: a phandle
// cell and one clock number cell, since the node has "#clock-cells = <1>".
#define __CELL_SIZE          4U
#define __ASSIGNED_ENTRY_SIZE (2U * __CELL_SIZE)

static const char* const g_sourceNames[Rp1SourceCount] = {
    [Rp1SourceCrystal] = "the crystal",
    [Rp1SourceSysPllPrimary] = "the SYS PLL primary output",
    [Rp1SourceSysPllSecondary] = "the SYS PLL secondary output",
    [Rp1SourceSystemClock] = "clk_sys"
};

void
Rp1ClocksInitialize(
    _Out_ Rp1ClockBlock_t* block,
    _In_  uuid_t           deviceId)
{
    memset(block, 0, sizeof(Rp1ClockBlock_t));
    block->DeviceId = deviceId;
    for (uint32_t i = 0; i < RP1_CLOCK_ROWS; i++) {
        block->Rows[i].Description = &g_clockTable[i];
        block->Rows[i].Support = Rp1ClockUnchecked;
        block->Rows[i].State = Rp1ClockIdle;
    }
}

/////////////////////////////////////////////////////////////////////////////
// Rates from the device tree.

// Device tree cells are big-endian.
static uint32_t
__ReadCell(
    _In_ const uint8_t* cell)
{
    return ((uint32_t)cell[0] << 24) | ((uint32_t)cell[1] << 16) |
           ((uint32_t)cell[2] << 8) | (uint32_t)cell[3];
}

static Rp1ClockRow_t*
__FindRow(
    _In_ Rp1ClockBlock_t* block,
    _In_ uint32_t         clock)
{
    for (uint32_t i = 0; i < RP1_CLOCK_ROWS; i++) {
        if (block->Rows[i].Description->Clock == clock) {
            return &block->Rows[i];
        }
    }
    return NULL;
}

oserr_t
Rp1ClocksDescribe(
    _InOut_ Rp1ClockBlock_t*            block,
    _In_    const DeviceFirmwareNode_t* node)
{
    const uint8_t* clocks;
    const uint8_t* rates;
    uint32_t       clocksLength = 0;
    uint32_t       ratesLength = 0;
    uint32_t       entryCount;
    uint32_t       rateCount;
    uint32_t       phandle;
    uint64_t       treeRates[RP1_CLOCK_ROWS] = { 0 };
    oserr_t        oserr;

    // Without rates nothing is assigned. Rates without "assigned-clocks"
    // are more rates than clocks, and are refused below.
    rates = DeviceFirmwareNodeProperty(node, "assigned-clock-rates", &ratesLength);
    if (rates == NULL) {
        NOTICE("RP1 %u: the node assigns no clock rates, every clock is served at the rate of its row",
               block->DeviceId);
        return OS_EOK;
    }
    clocks = DeviceFirmwareNodeProperty(node, "assigned-clocks", &clocksLength);

    if ((clocksLength % __ASSIGNED_ENTRY_SIZE) != 0 || (ratesLength % __CELL_SIZE) != 0) {
        ERROR("RP1 %u: assigned-clocks has %u bytes and assigned-clock-rates %u, expected multiples of %u and %u",
              block->DeviceId, clocksLength, ratesLength, __ASSIGNED_ENTRY_SIZE, __CELL_SIZE);
        return OS_EINVALPARAMS;
    }

    entryCount = clocksLength / __ASSIGNED_ENTRY_SIZE;
    rateCount = ratesLength / __CELL_SIZE;
    if (rateCount > entryCount) {
        ERROR("RP1 %u: assigned-clock-rates has %u rates for %u clocks", block->DeviceId, rateCount, entryCount);
        return OS_EINVALPARAMS;
    }

    // The entries must name this node, the only clock controller whose
    // number of clock cells the driver knows. Without its phandle no entry
    // can be read.
    oserr = DeviceFirmwareNodeU32(node, "phandle", &phandle);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: the node assigns clock rates but its phandle cannot be read: %u", block->DeviceId, oserr);
        return OS_ENOTSUPPORTED;
    }

    for (uint32_t i = 0; i < entryCount; i++) {
        const uint8_t* entry = clocks + (i * __ASSIGNED_ENTRY_SIZE);
        uint32_t       entryPhandle = __ReadCell(entry);
        uint32_t       clock = __ReadCell(entry + __CELL_SIZE);
        uint32_t       rate;
        Rp1ClockRow_t* row;

        if (entryPhandle != phandle) {
            ERROR("RP1 %u: assigned-clocks entry %u names node 0x%x, only the node itself (0x%x) is supported",
                  block->DeviceId, i, entryPhandle, phandle);
            return OS_ENOTSUPPORTED;
        }

        // An entry without a rate, or with rate 0, leaves the clock as it is.
        if (i >= rateCount) {
            continue;
        }
        rate = __ReadCell(rates + (i * __CELL_SIZE));
        row = __FindRow(block, clock);
        if (rate == 0 || row == NULL) {
            continue;
        }
        treeRates[row - &block->Rows[0]] = rate;
    }

    for (uint32_t i = 0; i < RP1_CLOCK_ROWS; i++) {
        block->Rows[i].TreeRate = treeRates[i];
    }
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Setup checks.

oserr_t
Rp1ClocksCheckRange(
    _In_ const Rp1ClockBlock_t* block,
    _In_ const DeviceIo_t*      registers)
{
    if (registers->Type != DeviceIoMemoryBased || registers->Access.Memory.Length < RP1_CLOCKS_MINIMUM_LENGTH) {
        ERROR("RP1 %u: the clock block needs a memory register range of 0x%x bytes (type %u, length 0x%zx)",
              block->DeviceId, RP1_CLOCKS_MINIMUM_LENGTH, registers->Type,
              registers->Type == DeviceIoMemoryBased ? registers->Access.Memory.Length : 0);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static uint32_t
__Read(
    _In_ Rp1ClockBlock_t* block,
    _In_ uint32_t         offset)
{
    return (uint32_t)DeviceIoRead(block->Registers, offset, RP1_REGISTER_WIDTH);
}

// Checks that the SYS PLL runs locked at 1 GHz. Returns the VCO rate, or 0
// when the PLL is not set up that way. Each register is read once.
static uint64_t
__CheckSysPll(
    _In_ Rp1ClockBlock_t* block)
{
    uint32_t value;

    value = __Read(block, RP1_PLL_SYS_CS);
    if ((value & (RP1_PLL_CS_LOCK | RP1_PLL_CS_REFDIV_MASK)) != (RP1_PLL_CS_LOCK | RP1_PLL_SYS_REFDIV_ONE)) {
        WARNING("RP1 %u: SYS PLL CS is 0x%x, a locked PLL with REFDIV %u is required",
                block->DeviceId, value, RP1_PLL_SYS_REFDIV_ONE);
        return 0;
    }

    value = __Read(block, RP1_PLL_SYS_PWR);
    if ((value & (RP1_PLL_PWR_PD | RP1_PLL_PWR_POSTDIVPD | RP1_PLL_PWR_VCOPD)) != 0) {
        WARNING("RP1 %u: SYS PLL PWR is 0x%x, the PLL, its VCO or its output dividers are powered down",
                block->DeviceId, value);
        return 0;
    }

    value = __Read(block, RP1_PLL_SYS_FBDIV_INT);
    if (value != RP1_PLL_SYS_FBDIV_1GHZ) {
        WARNING("RP1 %u: SYS PLL FBDIV_INT is %u, %u (1 GHz) is required",
                block->DeviceId, value, RP1_PLL_SYS_FBDIV_1GHZ);
        return 0;
    }

    value = __Read(block, RP1_PLL_SYS_FBDIV_FRAC);
    if (value != RP1_PLL_SYS_FBDIV_FRAC_NONE) {
        WARNING("RP1 %u: SYS PLL FBDIV_FRAC is 0x%x, a PLL without fraction is required", block->DeviceId, value);
        return 0;
    }
    return (RP1_XOSC_RATE_HZ / RP1_PLL_SYS_REFDIV_ONE) * RP1_PLL_SYS_FBDIV_1GHZ;
}

// Checks the primary output: POSTDIV1 times POSTDIV2 must be 5. Returns its
// rate, or 0.
static uint64_t
__CheckPrimary(
    _In_ Rp1ClockBlock_t* block,
    _In_ uint64_t         vcoRate)
{
    uint32_t value = __Read(block, RP1_PLL_SYS_PRIM);
    uint32_t divider = ((value >> RP1_PLL_PRIM_POSTDIV1_SHIFT) & RP1_PLL_PRIM_POSTDIV_MASK) *
                       ((value >> RP1_PLL_PRIM_POSTDIV2_SHIFT) & RP1_PLL_PRIM_POSTDIV_MASK);

    if (divider != RP1_PLL_SYS_PRIM_DIVIDER) {
        WARNING("RP1 %u: SYS PLL PRIM is 0x%x, the output dividers must divide by %u",
                block->DeviceId, value, RP1_PLL_SYS_PRIM_DIVIDER);
        return 0;
    }
    return vcoRate / divider;
}

// Checks the secondary output: out of reset, and dividing by 8. Returns its
// rate, or 0.
static uint64_t
__CheckSecondary(
    _In_ Rp1ClockBlock_t* block,
    _In_ uint64_t         vcoRate)
{
    uint32_t value = __Read(block, RP1_PLL_SYS_SEC);

    if ((value & (RP1_PLL_SEC_RST | RP1_PLL_SEC_DIV_MASK)) != RP1_PLL_SYS_SEC_DIV_125MHZ) {
        WARNING("RP1 %u: SYS PLL SEC is 0x%x, a running secondary output that divides by %u is required",
                block->DeviceId, value, RP1_PLL_SYS_SEC_DIV_125MHZ >> RP1_PLL_SEC_DIV_SHIFT);
        return 0;
    }
    return vcoRate / (RP1_PLL_SYS_SEC_DIV_125MHZ >> RP1_PLL_SEC_DIV_SHIFT);
}

// Checks that clk_sys runs from the primary output, undivided. Returns its
// rate, or 0.
static uint64_t
__CheckSystemClock(
    _In_ Rp1ClockBlock_t* block,
    _In_ uint64_t         primaryRate)
{
    uint32_t value;

    value = __Read(block, RP1_CLK_SYS_CTRL);
    if ((value & RP1_CLK_CTRL_SRC_MASK) != RP1_CLK_SYS_SRC_PLL_SYS) {
        WARNING("RP1 %u: clk_sys CTRL is 0x%x, clk_sys must run from the SYS PLL", block->DeviceId, value);
        return 0;
    }

    value = __Read(block, RP1_CLK_SYS_DIV_INT);
    if (value != RP1_CLK_DIV_INT_ONE) {
        WARNING("RP1 %u: clk_sys DIV_INT is %u, an undivided clock is required", block->DeviceId, value);
        return 0;
    }
    return primaryRate;
}

// Decides whether a row can be served, from the rate of its source and the
// rate the tree asks for.
static void
__DecideRow(
    _In_    Rp1ClockBlock_t* block,
    _InOut_ Rp1ClockRow_t*   row)
{
    const Rp1ClockDescription_t* description = row->Description;
    uint64_t                     sourceRate = block->SourceRates[description->Source];

    if (sourceRate == 0) {
        row->Support = Rp1ClockSourceStopped;
        WARNING("RP1 %u: clock %u (%s) is refused, %s is not set up as required",
                block->DeviceId, description->Clock, description->Name, g_sourceNames[description->Source]);
        return;
    }

    row->Rate = sourceRate / description->SourceDivider;
    if (row->TreeRate != 0 && row->TreeRate != row->Rate) {
        row->Support = Rp1ClockRateDiffers;
        WARNING("RP1 %u: clock %u (%s) is refused, the tree assigns %llu Hz and the driver runs it at %llu Hz",
                block->DeviceId, description->Clock, description->Name,
                (unsigned long long)row->TreeRate, (unsigned long long)row->Rate);
        return;
    }
    row->Support = Rp1ClockReady;
}

void
Rp1ClocksCheck(
    _InOut_ Rp1ClockBlock_t* block,
    _In_    DeviceIo_t*      registers)
{
    uint64_t vcoRate;

    block->Registers = registers;

    // The crystal runs whenever RP1 runs. Its rate is fixed by the board,
    // and the SYS PLL checks below only pass with a 50 MHz crystal.
    block->SourceRates[Rp1SourceCrystal] = RP1_XOSC_RATE_HZ;

    // Every other source comes from the SYS PLL. The firmware sets it up and
    // other RP1 blocks rely on it, so it is checked and never changed.
    vcoRate = __CheckSysPll(block);
    if (vcoRate != 0) {
        block->SourceRates[Rp1SourceSysPllPrimary] = __CheckPrimary(block, vcoRate);
        block->SourceRates[Rp1SourceSysPllSecondary] = __CheckSecondary(block, vcoRate);
    }
    if (block->SourceRates[Rp1SourceSysPllPrimary] != 0) {
        block->SourceRates[Rp1SourceSystemClock] = __CheckSystemClock(
            block,
            block->SourceRates[Rp1SourceSysPllPrimary]
        );
    }

    for (uint32_t i = 0; i < RP1_CLOCK_ROWS; i++) {
        __DecideRow(block, &block->Rows[i]);
    }
}

uint32_t
Rp1ClocksReadyCount(
    _In_ const Rp1ClockBlock_t* block)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < RP1_CLOCK_ROWS; i++) {
        if (block->Rows[i].Support == Rp1ClockReady) {
            count++;
        }
    }
    return count;
}

/////////////////////////////////////////////////////////////////////////////
// Clock requests.

// Finds the row of a clock number, or logs the number and returns NULL.
static Rp1ClockRow_t*
__RequestRow(
    _In_ Rp1ClockBlock_t* block,
    _In_ uint32_t         clock,
    _In_ const char*      request)
{
    Rp1ClockRow_t* row = __FindRow(block, clock);

    if (row == NULL) {
        ERROR("RP1 %u: %s for clock %u refused, the driver does not serve that clock",
              block->DeviceId, request, clock);
    }
    return row;
}

// Tells whether a row runs at its rate. See Rp1ClocksGetEnabled.
static bool
__RowRuns(
    _In_ Rp1ClockBlock_t*     block,
    _In_ const Rp1ClockRow_t* row)
{
    const Rp1ClockDescription_t* description = row->Description;
    uint32_t                     running = RP1_CLK_CTRL_ENABLE | RP1_CLK_CTRL_ENABLED;
    uint32_t                     control;
    uint32_t                     divider;

    if (row->Support != Rp1ClockReady) {
        return false;
    }

    if (description->Kind == Rp1ClockReadOnly) {
        return true;
    }

    control = __Read(block, description->Control);
    divider = __Read(block, description->Divider);
    return (control & running) == running &&
           (control & RP1_CLK_CTRL_AUXSRC_MASK) == description->AuxSource &&
           (divider & description->DividerMask) == RP1_CLK_DIV_INT_ONE;
}

// Adds a row to the end of the start order. The row must not be in it.
static void
__OrderAdd(
    _InOut_ Rp1ClockBlock_t* block,
    _In_    Rp1ClockRow_t*   row)
{
    // A row is in the list at most once, so the list cannot overflow.
    block->StartOrder[block->StartOrderCount++] = (uint32_t)(row - &block->Rows[0]);
}

// Removes a row from the start order, keeping the order of the others.
static void
__OrderRemove(
    _InOut_ Rp1ClockBlock_t* block,
    _In_    Rp1ClockRow_t*   row)
{
    uint32_t index = (uint32_t)(row - &block->Rows[0]);
    uint32_t kept = 0;

    for (uint32_t i = 0; i < block->StartOrderCount; i++) {
        if (block->StartOrder[i] != index) {
            block->StartOrder[kept++] = block->StartOrder[i];
        }
    }
    block->StartOrderCount = kept;
}

// Writes back the found values of a row that is started or has a restore
// pending. On failure the row stays in Rp1ClockRestorePending with the steps
// left to write.
static oserr_t
__RestoreRow(
    _InOut_ Rp1ClockBlock_t* block,
    _InOut_ Rp1ClockRow_t*   row)
{
    oserr_t oserr;

    oserr = Rp1StepsRestore(&row->Steps[0], &row->Changed);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: clock %u (%s) could not be put back as it was found: %u",
              block->DeviceId, row->Description->Clock, row->Description->Name, oserr);
        row->State = Rp1ClockRestorePending;
        return oserr;
    }

    row->State = Rp1ClockIdle;
    __OrderRemove(block, row);
    return OS_EOK;
}

// Logs whether RP1 reports a clock as running after its start. RP1 sets the
// ENABLED bit by itself once the output runs, and that needs a running input.
// A started clock without the bit has a stopped input, and the device behind
// it does not work, so that is a warning with the register value.
static void
__LogStarted(
    _In_ Rp1ClockBlock_t*     block,
    _In_ const Rp1ClockRow_t* row)
{
    uint32_t control = __Read(block, row->Description->Control);

    if (!(control & RP1_CLK_CTRL_ENABLED)) {
        WARNING("RP1 %u: clock %u (%s) was started but is not reported as running, control register 0x%x. "
                "Its input may be stopped", block->DeviceId, row->Description->Clock, row->Description->Name,
                control);
        return;
    }
    NOTICE("RP1 %u: clock %u (%s) runs at %llu Hz, control register 0x%x", block->DeviceId,
           row->Description->Clock, row->Description->Name, (unsigned long long)row->Rate, control);
}

// Fills in one step of a start. The value it finds is saved when it runs.
static void
__PlanStep(
    _In_    Rp1ClockBlock_t* block,
    _InOut_ Rp1ClockRow_t*   row,
    _In_    uint32_t         index,
    _In_    uint32_t         offset,
    _In_    uint32_t         clear,
    _In_    uint32_t         set)
{
    row->Steps[index] = (Rp1RegisterStep_t) {
        .Io = block->Registers,
        .Offset = offset,
        .Clear = clear,
        .Set = set,
        .Original = 0
    };
}

// Starts a switched row. A restore that is pending from an earlier failure
// is finished first. When a step fails, the steps before it are written back.
// If that fails as well, the restore error is returned, because the
// registers must be put back before anything else, and the step error is
// logged here so it is not lost.
static oserr_t
__StartRow(
    _InOut_ Rp1ClockBlock_t* block,
    _InOut_ Rp1ClockRow_t*   row)
{
    const Rp1ClockDescription_t* description = row->Description;
    oserr_t                      oserr;
    oserr_t                      cleanup;

    if (row->State == Rp1ClockRestorePending) {
        oserr = __RestoreRow(block, row);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    // Stop, switch the input, set the divider, start. See the top of the file.
    __PlanStep(block, row, 0, description->Control, RP1_CLK_CTRL_ENABLE, 0);
    __PlanStep(block, row, 1, description->Control, RP1_CLK_CTRL_AUXSRC_MASK, description->AuxSource);
    __PlanStep(block, row, 2, description->Divider, description->DividerMask, RP1_CLK_DIV_INT_ONE);
    __PlanStep(block, row, 3, description->Control, 0, RP1_CLK_CTRL_ENABLE);

    // The row joins the start order before the first write, so a teardown
    // finds it whatever happens below.
    row->Changed = 0;
    row->State = Rp1ClockStarted;
    __OrderAdd(block, row);

    oserr = Rp1StepsApply(&row->Steps[0], RP1_CLOCK_START_STEPS, &row->Changed);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: starting clock %u (%s) failed at step %u of %u: %u",
              block->DeviceId, description->Clock, description->Name, row->Changed, RP1_CLOCK_START_STEPS, oserr);
        cleanup = __RestoreRow(block, row);
        if (cleanup != OS_EOK) {
            return cleanup;
        }
        return oserr;
    }

    __LogStarted(block, row);
    return OS_EOK;
}

oserr_t
Rp1ClocksGetEnabled(
    _In_  Rp1ClockBlock_t* block,
    _In_  uint32_t         clock,
    _Out_ bool*            enabled)
{
    Rp1ClockRow_t* row = __RequestRow(block, clock, "reading the state");

    if (row == NULL) {
        return OS_EINVALPARAMS;
    }
    *enabled = __RowRuns(block, row);
    return OS_EOK;
}

oserr_t
Rp1ClocksSetEnabled(
    _In_ Rp1ClockBlock_t* block,
    _In_ uint32_t         clock,
    _In_ bool             enabled)
{
    Rp1ClockRow_t* row = __RequestRow(block, clock, enabled ? "starting" : "stopping");

    if (row == NULL) {
        return OS_EINVALPARAMS;
    }

    if (!enabled) {
        // Only what this driver changed is written back. See the top of the
        // file for a stop of a clock the driver did not start.
        if (row->State == Rp1ClockIdle) {
            TRACE("RP1 %u: clock %u was not started by the driver, nothing to stop", block->DeviceId, clock);
            return OS_EOK;
        }
        return __RestoreRow(block, row);
    }

    if (row->Support != Rp1ClockReady) {
        WARNING("RP1 %u: starting clock %u (%s) refused, the setup checks did not accept it (%u)",
                block->DeviceId, clock, row->Description->Name, row->Support);
        return OS_ENOTSUPPORTED;
    }

    if (row->Description->Kind == Rp1ClockReadOnly) {
        return OS_EOK;
    }

    if (row->State == Rp1ClockStarted) {
        NOTICE("RP1 %u: clock %u (%s) is already started by the driver, nothing is written",
               block->DeviceId, clock, row->Description->Name);
        return OS_EOK;
    }
    return __StartRow(block, row);
}

oserr_t
Rp1ClocksGetRate(
    _In_  Rp1ClockBlock_t* block,
    _In_  uint32_t         clock,
    _Out_ uint64_t*        rate)
{
    Rp1ClockRow_t* row = __RequestRow(block, clock, "reading the rate");

    if (row == NULL) {
        return OS_EINVALPARAMS;
    }

    // The contract lets a stopped clock report 0.
    *rate = __RowRuns(block, row) ? row->Rate : 0;
    return OS_EOK;
}

oserr_t
Rp1ClocksSetMinRate(
    _In_  Rp1ClockBlock_t* block,
    _In_  uint32_t         clock,
    _In_  uint64_t         minimum,
    _Out_ uint64_t*        rate)
{
    Rp1ClockRow_t* row = __RequestRow(block, clock, "raising the rate");
    uint64_t       current;

    if (row == NULL) {
        return OS_EINVALPARAMS;
    }

    // A minimum of 0 asks for nothing, so it is a broken request.
    if (minimum == 0) {
        ERROR("RP1 %u: raising the rate of clock %u refused, the minimum rate is 0", block->DeviceId, clock);
        return OS_EINVALPARAMS;
    }

    // Rates are fixed. A clock that is fast enough stays as it is, and
    // nothing can make a clock faster.
    current = __RowRuns(block, row) ? row->Rate : 0;
    if (current < minimum) {
        WARNING("RP1 %u: clock %u (%s) runs at %llu Hz, %llu Hz is asked and rates are fixed",
                block->DeviceId, clock, row->Description->Name,
                (unsigned long long)current, (unsigned long long)minimum);
        return OS_ENOTSUPPORTED;
    }

    *rate = current;
    return OS_EOK;
}

oserr_t
Rp1ClocksRestoreAll(
    _InOut_ Rp1ClockBlock_t* block)
{
    Rp1ClockRow_t* row;
    oserr_t        oserr;

    // The latest start is put back first. __RestoreRow removes the row from
    // the list, and a failure leaves it at the end for the next call.
    while (block->StartOrderCount != 0) {
        row = &block->Rows[block->StartOrder[block->StartOrderCount - 1]];
        oserr = __RestoreRow(block, row);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}
