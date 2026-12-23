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
 * The hardware side of the Broadcom BSC I2C driver: runs a transfer of any
 * number of messages on one controller. engine.c does the register work.
 *
 * A message goes over the bus in steps of at most 32 bytes. A START and the
 * address come before the first step of a message. Between two messages the
 * bus is kept, and the next one begins with a repeated START. One STOP comes
 * after the last step of the last message.
 *
 * The first register access of a controller is in its first transfer. That
 * transfer logs one line with the node and the register range before it
 * touches anything, so a board that stops there shows where.
 *
 * The engine has no lock. Its caller runs one transfer at a time.
 */

#ifndef __BRCMSTB_I2C_ENGINE_H__
#define __BRCMSTB_I2C_ENGINE_H__

#include <ddk/io.h>
#include <os/osdefs.h>

// Bytes of a node name for the log, with the terminating zero. A longer name
// is cut.
#define BSC_NAME_LENGTH 32U

// Time limit of one step, and of the wait for a free controller before it.
#define BSC_STEP_LIMIT_US 100000U

/**
 * @brief The two forms of the controller.
 */
enum BscChip {
    // Raspberry Pi 4. The HDMI block's own EDID reader holds the controller
    // until the driver takes it.
    BSC_CHIP_BCM2711,
    // Raspberry Pi 5.
    BSC_CHIP_BCM2712
};

/**
 * @brief What the driver has done with the hardware so far.
 */
enum BscEngineState {
    // No register has been read or written.
    BSC_ENGINE_UNTOUCHED,
    // The first transfer has set the controller up.
    BSC_ENGINE_READY,
    // The setup failed. Every transfer is refused. Logged once.
    BSC_ENGINE_FAULTED
};

/**
 * @brief The direction of a message.
 */
enum BscDirection {
    BSC_WRITE,
    BSC_READ
};

/**
 * @brief How a transfer ended on the bus.
 */
enum BscResult {
    BSC_RESULT_SUCCESS,
    // The address or a written byte got no acknowledge. The hardware has one
    // bit for both.
    BSC_RESULT_NACK,
    // A step or its message ran out of time.
    BSC_RESULT_TIMEOUT,
    // The controller still reported an earlier step when a new one was due.
    BSC_RESULT_BUSY
};

/**
 * @brief One message of a transfer. The caller fills everything but Moved.
 * Source is used by a write and Target by a read, each Length bytes long.
 * Moved counts the bytes of the steps that succeeded.
 */
typedef struct BscMessage {
    uint32_t          Address;
    enum BscDirection Direction;
    const uint8_t*    Source;
    uint8_t*          Target;
    uint32_t          Length;
    uint32_t          Moved;
} BscMessage_t;

/**
 * @brief A transfer: Count messages in the order they go over the bus. The
 * engine fills Result, and Completed with the number of messages that ran to
 * their end. After a failure Messages[Completed] is the one that failed.
 */
typedef struct BscTransfer {
    BscMessage_t*  Messages;
    uint32_t       Count;
    enum BscResult Result;
    uint32_t       Completed;
} BscTransfer_t;

/**
 * @brief One controller. Registers is its mapped range. AutoReader is the
 * mapped "auto-i2c" range of the BCM2711, and NULL on the BCM2712. SpeedBits
 * is the bus speed as bits of BSC_CONTROL. Name is the name of its node, for
 * the log. Logged holds one bit for each BscResult that has had its line, and
 * BSC_LOGGED_REGISTER.
 */
typedef struct BscEngine {
    char                Name[BSC_NAME_LENGTH];
    enum BscChip        Chip;
    enum BscEngineState State;
    uint32_t            BusHz;
    uint32_t            SpeedBits;
    DeviceIo_t*         Registers;
    DeviceIo_t*         AutoReader;
    uint32_t            Logged;
} BscEngine_t;

// Bit of BscEngine_t.Logged for the line of a refused register write or a
// clock that can't be read, past the bits of BscResult.
#define BSC_LOGGED_REGISTER 0x100U

/**
 * @brief Fill in an engine from the facts of its node. Touches no register.
 *
 * @param engine Engine to fill in.
 * @param name   Name of the node. Copied.
 * @param chip   Form of the controller.
 * @param busHz  The node's "clock-frequency".
 * @return OS_EOK, or OS_ENOTSUPPORTED for a speed the hardware does not have.
 */
__EXTERN oserr_t
BscEngineInitialize(
    _Out_ BscEngine_t* engine,
    _In_  const char*  name,
    _In_  enum BscChip chip,
    _In_  uint32_t     busHz);

/**
 * @brief Give an engine its register ranges and check their kind and length.
 * Touches no register, so the ranges need not be mapped yet.
 *
 * @param engine     Initialized engine.
 * @param registers  The controller's range. Must stay valid.
 * @param autoReader The "auto-i2c" range of a BCM2711, NULL on a BCM2712.
 * @return OS_EOK, or OS_ENOTSUPPORTED for a range that is missing, too short
 *         or not memory.
 */
__EXTERN oserr_t
BscEngineAttach(
    _InOut_ BscEngine_t* engine,
    _In_    DeviceIo_t*  registers,
    _In_    DeviceIo_t*  autoReader);

/**
 * @brief The time limit of one message: ten times its time on the wire at the
 * speed of the bus, and at least 300 ms (contracts/i2c.gr).
 *
 * @param length Bytes of the message.
 * @param busHz  Speed of the bus.
 * @return The limit in microseconds.
 */
__EXTERN uint64_t
BscMessageLimitUs(
    _In_ uint32_t length,
    _In_ uint32_t busHz);

/**
 * @brief Run a transfer and wait for its end. The first call sets the
 * controller up. The job sleeps while it waits. The caller must not run two
 * transfers of one engine at the same time.
 *
 * Each step has BSC_STEP_LIMIT_US, and each message BscMessageLimitUs. The
 * first failure ends the transfer.
 *
 * @param engine   Attached engine with mapped ranges.
 * @param transfer The messages.
 * @return OS_EOK when the transfer reached the bus. transfer->Result says how
 *         it ended.
 *         OS_EINVALPARAMS for no message, a message without bytes or data, or
 *         an address above 0x7F.
 *         OS_ENOTSUPPORTED for a message above BSC_STEP_BYTES that another
 *         message follows (see engine.c).
 *         OS_EDEVFAULT when the setup of the controller failed, now or
 *         before.
 *         OS_EUNKNOWN when the monotonic clock can't be read.
 *         The error of a refused register write.
 *         The checks of the arguments come before any register access.
 */
__EXTERN oserr_t
BscEngineTransfer(
    _InOut_ BscEngine_t*   engine,
    _InOut_ BscTransfer_t* transfer);

#endif //!__BRCMSTB_I2C_ENGINE_H__
