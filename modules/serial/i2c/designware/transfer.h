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
 * One transfer of the DesignWare I2C driver: its state while the core runs it, what the
 * driver refuses, how long it may take, and what is reported when it fails. This file
 * touches no register. engine.c does.
 */

#ifndef __DESIGNWARE_I2C_TRANSFER_H__
#define __DESIGNWARE_I2C_TRANSFER_H__

#include <ddk/i2c/i2c-controller.h>
#include <os/osdefs.h>

/**
 * @brief Where the transfer of a controller is.
 */
enum DesignwareRunState {
    // The core runs nothing. Zeroed memory is in this state.
    DESIGNWARE_RUN_IDLE = 0,
    // The core is enabled and its events belong to the transfer.
    DESIGNWARE_RUN_ACTIVE,
    // The transfer is over, and Result says how.
    DESIGNWARE_RUN_ENDED
};

/**
 * @brief How a transfer ended.
 */
enum DesignwareResult {
    DESIGNWARE_RESULT_SUCCESS = 0,
    // No device answered an address.
    DESIGNWARE_RESULT_ADDRESS_NACK,
    // The device refused a written byte.
    DESIGNWARE_RESULT_DATA_NACK,
    DESIGNWARE_RESULT_ARBITRATION_LOST,
    // The core sent a STOP before every message was through. Some builds of the core do
    // that when the transmit FIFO runs empty (see engine.h).
    DESIGNWARE_RESULT_ENDED_EARLY,
    // A FIFO ran over, or was read while empty.
    DESIGNWARE_RESULT_FIFO_ERROR,
    // The core ended the transfer for another reason.
    DESIGNWARE_RESULT_ABORTED,
    // The time limit ran out, or the bus did not become free.
    DESIGNWARE_RESULT_TIMEOUT,
    // The registers read all ones.
    DESIGNWARE_RESULT_NO_ANSWER
};

/**
 * @brief The running transfer of a controller. Transfer is what the I2C library handed
 * over, and its Moved fields are filled while bytes come in. QueueMessage and QueueOffset
 * name the next byte that needs a command. ReadMessage names the read message that the next
 * received byte belongs to. Pending counts the bytes that were asked for and have not
 * come in. AbortSource is DW_ABORT_SOURCE of a transfer that the core ended.
 */
typedef struct DesignwareRun {
    I2CTransfer_t*          Transfer;
    enum DesignwareRunState State;
    enum DesignwareResult   Result;
    uint32_t                QueueMessage;
    uint32_t                QueueOffset;
    uint32_t                ReadMessage;
    uint32_t                Pending;
    uint32_t                AbortSource;
} DesignwareRun_t;

/**
 * @brief Refuse a transfer that the core can't do. Comes before any register access.
 *
 * The core has one target register, which is only written while the core is disabled. So
 * all messages of a transfer must have the same address.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED for messages to more than one address.
 */
__EXTERN oserr_t
DesignwareTransferCheck(
    _In_ const I2CTransfer_t* transfer);

/**
 * @brief The time limit of a transfer in microseconds: the sum of what contracts/i2c.gr
 * gives each of its messages, and at least one second.
 */
__EXTERN uint64_t
DesignwareTransferLimitUs(
    _In_ const I2CTransfer_t* transfer,
    _In_ uint32_t             busHz);

/**
 * @brief Fill in Status, Completed and the Moved fields of the writes when a transfer is
 * over.
 *
 * After a failure the core does not say which message failed, as the commands of several
 * messages wait in its FIFO together. Only messages that surely ended are counted. Those
 * are the ones before the last received byte, and the message of that byte when it is
 * complete.
 */
__EXTERN void
DesignwareTransferReport(
    _InOut_ DesignwareRun_t* run);

/**
 * @brief What a result means, for the log.
 */
__EXTERN const char*
DesignwareResultName(
    _In_ enum DesignwareResult result);

#endif //!__DESIGNWARE_I2C_TRANSFER_H__
