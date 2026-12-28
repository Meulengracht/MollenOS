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
 * What the DesignWare I2C driver refuses, how long a transfer may take and what is
 * reported. See transfer.h.
 */

#include "transfer.h"

// The limits of the I2C contract for one message: at least 300 ms, and ten times the time
// of its bytes on the wire (9 bits per byte with the acknowledge).
#define __MESSAGE_MINIMUM_US 300000U
#define __BITS_PER_BYTE      9U
#define __SAFETY_FACTOR      10U
#define __MICROSECONDS       1000000U

// Linux gives a whole transfer one second (i2c_register_adapter).
#define __TRANSFER_MINIMUM_US 1000000U

oserr_t
DesignwareTransferCheck(
    _In_ const I2CTransfer_t* transfer)
{
    for (uint32_t i = 1; i < transfer->Count; i++) {
        if (transfer->Messages[i].Address != transfer->Messages[0].Address) {
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

uint64_t
DesignwareTransferLimitUs(
    _In_ const I2CTransfer_t* transfer,
    _In_ uint32_t             busHz)
{
    uint64_t sumUs = 0;
    uint64_t messageUs;

    for (uint32_t i = 0; i < transfer->Count; i++) {
        messageUs = ((uint64_t)transfer->Messages[i].Length * __BITS_PER_BYTE * __SAFETY_FACTOR * __MICROSECONDS) /
                    busHz;
        sumUs += messageUs < __MESSAGE_MINIMUM_US ? __MESSAGE_MINIMUM_US : messageUs;
    }
    return sumUs < __TRANSFER_MINIMUM_US ? __TRANSFER_MINIMUM_US : sumUs;
}

// Counts the messages that surely ended in a transfer that failed. A byte of a read only
// comes after every message before it.
static uint32_t
__CountEnded(
    _In_ const I2CTransfer_t* transfer)
{
    for (uint32_t i = transfer->Count; i > 0; i--) {
        const I2CMessage_t* message = &transfer->Messages[i - 1U];

        if (message->Direction == CTT_I2C_DIRECTION_READ && message->Moved != 0) {
            return message->Moved == message->Length ? i : i - 1U;
        }
    }
    return 0;
}

static enum ctt_i2c_status
__ToContractStatus(
    _In_ enum DesignwareResult result)
{
    switch (result) {
        case DESIGNWARE_RESULT_SUCCESS: return CTT_I2C_STATUS_SUCCESS;
        case DESIGNWARE_RESULT_ADDRESS_NACK: return CTT_I2C_STATUS_ADDRESS_NACK;
        case DESIGNWARE_RESULT_DATA_NACK: return CTT_I2C_STATUS_DATA_NACK;
        case DESIGNWARE_RESULT_ARBITRATION_LOST: return CTT_I2C_STATUS_ARBITRATION_LOST;
        case DESIGNWARE_RESULT_TIMEOUT: return CTT_I2C_STATUS_TIMEOUT;
        default: return CTT_I2C_STATUS_BUS_ERROR;
    }
}

void
DesignwareTransferReport(
    _InOut_ DesignwareRun_t* run)
{
    I2CTransfer_t* transfer = run->Transfer;

    transfer->Status = __ToContractStatus(run->Result);
    transfer->Completed = run->Result == DESIGNWARE_RESULT_SUCCESS ? transfer->Count : __CountEnded(transfer);
    for (uint32_t i = 0; i < transfer->Completed; i++) {
        if (transfer->Messages[i].Direction == CTT_I2C_DIRECTION_WRITE) {
            transfer->Messages[i].Moved = transfer->Messages[i].Length;
        }
    }
}

const char*
DesignwareResultName(
    _In_ enum DesignwareResult result)
{
    switch (result) {
        case DESIGNWARE_RESULT_SUCCESS: return "done";
        case DESIGNWARE_RESULT_ADDRESS_NACK: return "no answer to the address (NACK)";
        case DESIGNWARE_RESULT_DATA_NACK: return "a written byte was refused (NACK)";
        case DESIGNWARE_RESULT_ARBITRATION_LOST: return "arbitration lost";
        case DESIGNWARE_RESULT_ENDED_EARLY: return "the controller ended the transfer early, its FIFO may have run empty";
        case DESIGNWARE_RESULT_FIFO_ERROR: return "a FIFO ran over or was read while empty";
        case DESIGNWARE_RESULT_ABORTED: return "the controller ended the transfer";
        case DESIGNWARE_RESULT_TIMEOUT: return "timed out";
        case DESIGNWARE_RESULT_NO_ANSWER: return "the controller does not answer";
        default: return "unknown";
    }
}
