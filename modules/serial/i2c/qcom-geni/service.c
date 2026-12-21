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
 * GENI I2C contract: checks a transfer call, maps the client's read buffer
 * and runs the transaction (contracts/i2c.gr).
 *
 * The read buffer is mapped before the transaction and the engine writes the
 * read bytes straight into it, so they are not copied once more. Written
 * bytes come inside the call.
 */

#include <ddk/service-caller.h>
#include <ddk/utils.h>
#include <gracht/server.h>
#include <os/convert/grants.h>
#include <stdatomic.h>

#include <ctt_i2c_service_server.h>

#include "geni-i2c.h"

extern gracht_server_t* __crt_get_module_server(void);

// The 7-bit addresses a target may have. 0x00 to 0x07 and 0x78 to 0x7F are
// reserved by the I2C specification (general call, other bus formats and
// 10-bit addressing).
#define __ADDRESS_FIRST 0x08U
#define __ADDRESS_LAST  0x77U

// Lines that could repeat with every call are logged once for the module.
// A client that hands over a buffer the driver can't map would do so on
// every call. An answer can't be sent to a client that stopped waiting,
// which happens in normal use. Calls run as jobs of their own, so the marks
// are atomic.
enum __OnceLog {
    __ONCE_NOT_LOGGED = 0,
    __ONCE_LOGGED
};

static _Atomic(enum __OnceLog) g_mapLog = __ONCE_NOT_LOGGED;
static _Atomic(enum __OnceLog) g_answerLog = __ONCE_NOT_LOGGED;

static enum ctt_i2c_status
__ToContractStatus(
    _In_ enum GeniMessageResult result)
{
    switch (result) {
        case GENI_RESULT_SUCCESS: return CTT_I2C_STATUS_SUCCESS;
        case GENI_RESULT_ADDRESS_NACK: return CTT_I2C_STATUS_ADDRESS_NACK;
        case GENI_RESULT_DATA_NACK: return CTT_I2C_STATUS_DATA_NACK;
        case GENI_RESULT_TIMEOUT: return CTT_I2C_STATUS_TIMEOUT;
        case GENI_RESULT_ARBITRATION_LOST: return CTT_I2C_STATUS_ARBITRATION_LOST;
        default: return CTT_I2C_STATUS_BUS_ERROR;
    }
}

// Checks the arguments of a call against the contract's limits.
static oserr_t
__CheckCall(
    _In_ uint16_t address,
    _In_ uint32_t writeLength,
    _In_ uint32_t readLength)
{
    if (address < __ADDRESS_FIRST || address > __ADDRESS_LAST) {
        return OS_EINVALPARAMS;
    }

    if (writeLength == 0 && readLength == 0) {
        return OS_EINVALPARAMS;
    }

    if (writeLength > CTT_I2C_LIMIT_WRITE_BYTES || readLength > CTT_I2C_LIMIT_READ_BYTES) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Gives the caller of a call: the principal the kernel put on its message.
// A message without credentials gives 0, so all such callers count as one
// caller in the controller's queue. Who may call at all is not decided yet
// (I18 of docs/acpi-input-design.md), so they are not refused.
static uint64_t
__CallerOf(
    _In_ const struct gracht_message* message)
{
    const struct gracht_security_context* security;

    security = gracht_server_get_security_context(message);
    if (!ServiceIsAuthenticatedCaller(security)) {
        return 0;
    }
    return security->principal;
}

// Maps the client's read buffer for writing. The buffer must hold at least
// readLength bytes.
static oserr_t
__MapReadBuffer(
    _In_  const struct sys_shm_transfer* description,
    _In_  uint32_t                       readLength,
    _Out_ OSHandle_t*                    mapping)
{
    SHMTransfer_t transfer;
    oserr_t       status;

    status = __FromSysSHMTransfer(description, &transfer);
    if (status != OS_EOK) {
        return status;
    }

    if (__SHMTransferLength(&transfer) < readLength) {
        return OS_EINVALPARAMS;
    }
    return __SHMTransferMap(&transfer, SHM_ACCESS_READ | SHM_ACCESS_WRITE, mapping);
}

void
ctt_i2c_transfer_invocation(
    _In_ struct gracht_message*         message,
    _In_ const uuid_t                   deviceId,
    _In_ const uint16_t                 address,
    _In_ const uint8_t*                 writeData,
    _In_ const uint32_t                 writeData_count,
    _In_ const uint32_t                 readLength,
    _In_ const struct sys_shm_transfer* readBuffer)
{
    GeniTransfer_t transfer = { 0 };
    OSHandle_t     mapping;
    oserr_t        status;
    int            result;

    status = __CheckCall(address, writeData_count, readLength);
    if (status == OS_EOK && readLength != 0) {
        status = __MapReadBuffer(readBuffer, readLength, &mapping);
        if (status != OS_EOK && atomic_exchange(&g_mapLog, __ONCE_LOGGED) == __ONCE_NOT_LOGGED) {
            ERROR("geni-i2c %u: mapping the client's read buffer failed (%u), later failures are not logged",
                  deviceId, status);
        }
    }

    if (status == OS_EOK) {
        transfer.Caller = __CallerOf(message);
        transfer.Address = address;
        transfer.WriteData = writeData;
        transfer.WriteLength = writeData_count;
        transfer.ReadData = readLength != 0 ? SHMBuffer(&mapping) : NULL;
        transfer.ReadLength = readLength;
        status = GeniControllerTransfer(deviceId, &transfer);

        // The engine is done with the buffer when the transfer returns, also
        // after a timeout: the command was stopped first.
        if (readLength != 0) {
            OSHandleDestroy(&mapping);
        }
    }

    result = ctt_i2c_transfer_response(
        message,
        status,
        __ToContractStatus(transfer.Result),
        transfer.Written,
        transfer.Read
    );
    if (result && atomic_exchange(&g_answerLog, __ONCE_LOGGED) == __ONCE_NOT_LOGGED) {
        ERROR("geni-i2c %u: sending the transfer answer failed (%i), later failures are not logged",
              deviceId, result);
    }
}

oserr_t
GeniServiceRegister(void)
{
    int result;

    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_i2c_server_protocol);
    if (result) {
        ERROR("geni-i2c: registering the I2C protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}
