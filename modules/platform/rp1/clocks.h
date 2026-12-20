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
 * The clock block of RP1 ("raspberrypi,rp1-clocks"). See clocks.c for the
 * clock table and the register work. Nothing here calls deviced, so every
 * function that takes an attached block is safe in a clock request handler.
 */

#ifndef __RP1_CLOCKS_H__
#define __RP1_CLOCKS_H__

#include <ddk/devices/firmware-node.h>
#include <ddk/io.h>
#include <os/osdefs.h>

#include "steps.h"

// Number of clocks the driver serves, one row each.
#define RP1_CLOCK_ROWS 5U

// Register steps of one start: stop, switch the input, set the divider,
// start.
#define RP1_CLOCK_START_STEPS 4U

/**
 * @brief The inputs a clock row runs from. The setup checks confirm each one
 * and compute its rate.
 */
enum Rp1ClockSource {
    // The 50 MHz crystal. It runs whenever RP1 runs.
    Rp1SourceCrystal,
    // The primary output of the SYS PLL, 200 MHz.
    Rp1SourceSysPllPrimary,
    // The secondary output of the SYS PLL, 125 MHz.
    Rp1SourceSysPllSecondary,
    // clk_sys as the firmware set it up: from the primary output, undivided.
    Rp1SourceSystemClock,
    Rp1SourceCount
};

/**
 * @brief Whether the driver changes the registers of a clock.
 */
enum Rp1ClockKind {
    // The firmware runs the clock. Nothing is ever written for it.
    Rp1ClockReadOnly,
    // The driver starts and stops the clock.
    Rp1ClockSwitched
};

/**
 * @brief Whether a row can be served, decided once at setup.
 */
enum Rp1ClockSupport {
    // The setup checks have not run yet.
    Rp1ClockUnchecked,
    // The source runs and the tree asks for no other rate.
    Rp1ClockReady,
    // The setup checks found the source of the row not running as expected.
    Rp1ClockSourceStopped,
    // "assigned-clock-rates" asks for another rate than the row has.
    Rp1ClockRateDiffers
};

/**
 * @brief Where a switched clock is in its life.
 */
enum Rp1ClockState {
    // The driver has not changed the clock. Nothing is saved.
    Rp1ClockIdle,
    // The driver started the clock and holds the values it found.
    Rp1ClockStarted,
    // A start or a stop failed and the found values could not all be
    // written back. The next start, stop or teardown writes them back first.
    Rp1ClockRestorePending
};

/**
 * @brief Fixed description of one row of the clock table.
 * Rate of the row: the rate of Source divided by SourceDivider.
 * Control, Divider, DividerMask and AuxSource are used by switched rows only.
 * Starting such a clock writes AuxSource into the AUXSRC field of Control and
 * 1 into the DividerMask bits of Divider.
 */
typedef struct Rp1ClockDescription {
    uint32_t             Clock;
    const char*          Name;
    enum Rp1ClockKind    Kind;
    enum Rp1ClockSource  Source;
    uint32_t             SourceDivider;
    uint32_t             Control;
    uint32_t             Divider;
    uint32_t             DividerMask;
    uint32_t             AuxSource;
} Rp1ClockDescription_t;

/**
 * @brief One row of the clock table and its state.
 * Rate is the rate of the row in Hz, valid once Support is Rp1ClockReady.
 * TreeRate is the rate "assigned-clock-rates" gives for the clock, or 0 when
 * the property does not list it. Steps hold the register changes of the
 * last start with the values they found. Changed counts the steps from the
 * start that still have to be written back.
 */
typedef struct Rp1ClockRow {
    const Rp1ClockDescription_t* Description;
    uint64_t                     Rate;
    uint64_t                     TreeRate;
    enum Rp1ClockSupport         Support;
    enum Rp1ClockState           State;
    Rp1RegisterStep_t            Steps[RP1_CLOCK_START_STEPS];
    uint32_t                     Changed;
} Rp1ClockRow_t;

/**
 * @brief The clock block of one device.
 * Registers is the acquired register range, set by Rp1ClocksCheck.
 * SourceRates holds the rate of each source in Hz, or 0 for a source that the
 * setup checks did not confirm. StartOrder lists the rows that are not idle
 * as indexes into Rows, in the order they were started, and StartOrderCount
 * says how many. Teardown restores them from the end of the list.
 */
typedef struct Rp1ClockBlock {
    uuid_t        DeviceId;
    DeviceIo_t*   Registers;
    uint64_t      SourceRates[Rp1SourceCount];
    Rp1ClockRow_t Rows[RP1_CLOCK_ROWS];
    uint32_t      StartOrder[RP1_CLOCK_ROWS];
    uint32_t      StartOrderCount;
} Rp1ClockBlock_t;

/**
 * @brief Fill a block with the clock table. Every row starts idle and
 * unchecked.
 *
 * @param block Block to fill.
 * @param deviceId Device ID that deviced gave the clock block, for logging.
 */
__EXTERN void
Rp1ClocksInitialize(
    _Out_ Rp1ClockBlock_t* block,
    _In_  uuid_t           deviceId);

/**
 * @brief Read the rates the tree assigns to the clocks of the table, from
 * "assigned-clocks" and "assigned-clock-rates" of the block's own node.
 * Entry i of "assigned-clocks" is a phandle and a clock number. It belongs to
 * entry i of "assigned-clock-rates". A rate of 0, an entry without a rate and
 * a clock number the table does not have are skipped. When a clock is listed
 * twice, the last rate counts, as Linux applies the entries in order.
 *
 * @param block Initialized block.
 * @param node Firmware node of the device.
 * @return OS_EOK, OS_EINVALPARAMS for a property whose length does not fit
 *         its layout or more rates than clocks, or OS_ENOTSUPPORTED for an
 *         entry that names another node than the block's own, or entries
 *         when the node has no "phandle". Rows are unchanged on failure.
 */
__EXTERN oserr_t
Rp1ClocksDescribe(
    _InOut_ Rp1ClockBlock_t*            block,
    _In_    const DeviceFirmwareNode_t* node);

/**
 * @brief Check that a register range can hold the clock block.
 *
 * @param block Block, for logging.
 * @param registers Register range from DeviceGetResources, not yet acquired.
 * @return OS_EOK, or OS_ENOTSUPPORTED for a range that is not memory or is
 *         shorter than RP1_CLOCKS_MINIMUM_LENGTH.
 */
__EXTERN oserr_t
Rp1ClocksCheckRange(
    _In_ const Rp1ClockBlock_t* block,
    _In_ const DeviceIo_t*      registers);

/**
 * @brief Attach the acquired register range and run the setup checks: the
 * SYS PLL, its two outputs and clk_sys, as the firmware left them. Then
 * decide for every row whether it can be served. Reads registers only.
 * A failed check is logged and makes the rows of that source refused. It
 * does not fail the call.
 *
 * @param block Described block.
 * @param registers Acquired range that passed Rp1ClocksCheckRange. Must stay
 *                  acquired while the block is attached.
 */
__EXTERN void
Rp1ClocksCheck(
    _InOut_ Rp1ClockBlock_t* block,
    _In_    DeviceIo_t*      registers);

/**
 * @brief Count the rows that can be served.
 */
__EXTERN uint32_t
Rp1ClocksReadyCount(
    _In_ const Rp1ClockBlock_t* block);

/**
 * @brief Read whether a clock runs at the rate of its row. A read-only row
 * runs once the setup checks confirmed its source. A switched row runs when
 * its CTRL has ENABLE and ENABLED set, and its input and divider are the ones
 * of the row. A row that cannot be served never runs.
 *
 * @param block Checked block.
 * @param clock Clock number of the tree.
 * @param enabled Receives the answer. Unchanged on failure.
 * @return OS_EOK, or OS_EINVALPARAMS for a clock the table does not have.
 */
__EXTERN oserr_t
Rp1ClocksGetEnabled(
    _In_  Rp1ClockBlock_t* block,
    _In_  uint32_t         clock,
    _Out_ bool*            enabled);

/**
 * @brief Start a clock at the rate of its row, or stop a clock this driver
 * started. The behaviour for each case is described at the top of clocks.c.
 *
 * @param block Checked block.
 * @param clock Clock number of the tree.
 * @param enabled True to start, false to stop.
 * @return OS_EOK, OS_EINVALPARAMS for a clock the table does not have,
 *         OS_ENOTSUPPORTED when starting a row that cannot be served, or the
 *         error of a register write.
 */
__EXTERN oserr_t
Rp1ClocksSetEnabled(
    _In_ Rp1ClockBlock_t* block,
    _In_ uint32_t         clock,
    _In_ bool             enabled);

/**
 * @brief Read the rate of a clock: the rate of its row while it runs (as
 * Rp1ClocksGetEnabled decides), and 0 while it does not.
 *
 * @param block Checked block.
 * @param clock Clock number of the tree.
 * @param rate Receives the rate in Hz. Unchanged on failure.
 * @return OS_EOK, or OS_EINVALPARAMS for a clock the table does not have.
 */
__EXTERN oserr_t
Rp1ClocksGetRate(
    _In_  Rp1ClockBlock_t* block,
    _In_  uint32_t         clock,
    _Out_ uint64_t*        rate);

/**
 * @brief Make sure a clock runs at minimum Hz or faster. Rates are fixed, so
 * nothing is ever written: a clock that is fast enough is left as it is, and
 * any other request fails.
 *
 * @param block Checked block.
 * @param clock Clock number of the tree.
 * @param minimum Lowest rate the caller accepts, in Hz.
 * @param rate Receives the current rate on OS_EOK.
 * @return OS_EOK when the clock runs at minimum or faster, OS_EINVALPARAMS for
 *         a minimum of 0 or a clock the table does not have, or
 *         OS_ENOTSUPPORTED when the clock runs slower or is stopped.
 */
__EXTERN oserr_t
Rp1ClocksSetMinRate(
    _In_  Rp1ClockBlock_t* block,
    _In_  uint32_t         clock,
    _In_  uint64_t         minimum,
    _Out_ uint64_t*        rate);

/**
 * @brief Write back the found values of every clock this driver started, or
 * whose restore is pending, latest start first. Used on teardown, once the
 * block no longer serves requests.
 *
 * @param block Block. A block that never got its registers has no started
 *              clock, and nothing is written.
 * @return OS_EOK, or the error of the restore that failed. The clocks not yet
 *         restored keep their state, so a later call continues.
 */
__EXTERN oserr_t
Rp1ClocksRestoreAll(
    _InOut_ Rp1ClockBlock_t* block);

#endif //!__RP1_CLOCKS_H__
