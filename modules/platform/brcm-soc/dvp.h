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
 * The registers of one HDMI "dvp" block ("brcm,brcm2711-dvp") of the BCM2711
 * (Raspberry Pi 4) and BCM2712 (Raspberry Pi 5): its six reset lines and its
 * two clock gates. See dvp.c.
 */

#ifndef __BRCM_SOC_DVP_H__
#define __BRCM_SOC_DVP_H__

#include <ddk/io.h>
#include <os/osdefs.h>

// Offset of the reset register (SW_INIT). Bit n holds reset line n. A set
// bit holds the device on that line in reset.
#define DVP_RESET_REGISTER 0x04U

// Offset of the register (MISC_CONFIG) with the two clock gates. A set bit
// stops the clock.
#define DVP_GATE_REGISTER 0x08U

// Bits of the clock gates in the gate register, for clock 0 and clock 1.
#define DVP_GATE_CLOCK0_BIT 3U
#define DVP_GATE_CLOCK1_BIT 4U

// The number of reset lines and clocks the block has.
#define DVP_RESET_COUNT 6U
#define DVP_CLOCK_COUNT 2U

// The register range must reach the end of the gate register. The tree
// gives the block 0x10 bytes.
#define DVP_MINIMUM_LENGTH (DVP_GATE_REGISTER + 4U)

/**
 * @brief Whether the block serves its clock gates, decided once from the
 * rate of its parent clock during setup.
 */
enum DvpParent {
    // The rate of the parent clock could not be read, or is zero. Only the
    // reset lines are served. A zeroed block starts here.
    DvpParentUnusable = 0,
    // The parent clock runs at ParentRate. The clock gates are served.
    DvpParentRunning
};

/**
 * @brief One dvp block. Registers is the acquired register window, valid
 * from DvpAttach until the caller releases it. ParentRate is valid while
 * Parent is DvpParentRunning.
 */
typedef struct DvpBlock {
    uuid_t         DeviceId;
    enum DvpParent Parent;
    uint64_t       ParentRate;
    DeviceIo_t*    Registers;
} DvpBlock_t;

/**
 * @brief Set up a block record without touching any register.
 *
 * @param block    Block to set up.
 * @param deviceId Device ID that deviced gave the block.
 */
__EXTERN void
DvpInitialize(
    _Out_ DvpBlock_t* block,
    _In_  uuid_t      deviceId);

/**
 * @brief Check that a register window is long enough and attach it. Reads
 * and writes nothing.
 *
 * @param block     Initialized block.
 * @param registers Register window. Must stay valid while attached.
 * @return OS_EOK, or OS_ENOTSUPPORTED for a window that is not memory or is
 *         shorter than DVP_MINIMUM_LENGTH bytes.
 */
__EXTERN oserr_t
DvpAttach(
    _InOut_ DvpBlock_t* block,
    _In_    DeviceIo_t* registers);

/**
 * @brief Read the rate of the parent clock, clock 0 of the device's own
 * "clocks" property, from deviced. The device must be prepared. Sets Parent
 * and logs why the clock gates are not served when the rate cannot be used.
 * Reads no register.
 *
 * @param block Initialized block of a prepared device.
 */
__EXTERN void
DvpReadParent(
    _InOut_ DvpBlock_t* block);

/**
 * @brief Put a reset line into reset (assert, the bit is set) or let the
 * device on it run (deassert, the bit is cleared). The caller serializes all
 * calls for one block.
 *
 * @param block    Attached block.
 * @param line     Reset line, 0 to DVP_RESET_COUNT - 1.
 * @param asserted Nonzero to put the line into reset.
 * @return OS_EOK, OS_EINVALPARAMS for a line the block does not have, or the
 *         error of the register write.
 */
__EXTERN oserr_t
DvpResetSet(
    _In_ DvpBlock_t* block,
    _In_ uint32_t    line,
    _In_ int         asserted);

/**
 * @brief Read whether a clock gate lets its clock run (the bit is clear).
 *
 * @param block   Attached block.
 * @param clock   Clock, 0 or 1.
 * @param enabled Receives nonzero when the clock runs. Unchanged on failure.
 * @return OS_EOK, or OS_EINVALPARAMS for a clock the block does not serve.
 */
__EXTERN oserr_t
DvpClockGetEnabled(
    _In_  DvpBlock_t* block,
    _In_  uint32_t    clock,
    _Out_ int*        enabled);

/**
 * @brief Let a clock run (the bit is cleared) or stop it (the bit is set).
 *
 * @param block   Attached block.
 * @param clock   Clock, 0 or 1.
 * @param enabled Nonzero to let the clock run.
 * @return OS_EOK, OS_EINVALPARAMS for a clock the block does not serve, or
 *         the error of the register write.
 */
__EXTERN oserr_t
DvpClockSetEnabled(
    _In_ DvpBlock_t* block,
    _In_ uint32_t    clock,
    _In_ int         enabled);

/**
 * @brief Read the rate of a clock. Both clocks run at the rate of the parent
 * clock. Reads no register.
 *
 * @param rate Receives the rate in Hz. Unchanged on failure.
 * @return OS_EOK, or OS_EINVALPARAMS for a clock the block does not serve.
 */
__EXTERN oserr_t
DvpClockGetRate(
    _In_  DvpBlock_t* block,
    _In_  uint32_t    clock,
    _Out_ uint64_t*   rate);

/**
 * @brief Make a clock run at a rate or faster. The block cannot change the
 * rate of a clock, which is the rate of the parent clock. A clock that runs
 * fast enough is left as it is, as clock.gr asks.
 *
 * @param minimum Lowest acceptable rate in Hz.
 * @param rate    Receives the rate of the clock on OS_EOK. Unchanged on
 *                failure.
 * @return OS_EOK when the parent rate is minimum or faster,
 *         OS_EINVALPARAMS for a clock the block does not serve or a minimum
 *         of 0, or OS_ENOTSUPPORTED when the parent rate is slower.
 */
__EXTERN oserr_t
DvpClockSetMinRate(
    _In_  DvpBlock_t* block,
    _In_  uint32_t    clock,
    _In_  uint64_t    minimum,
    _Out_ uint64_t*   rate);

#endif //!__BRCM_SOC_DVP_H__
