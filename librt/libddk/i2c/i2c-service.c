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
 * Shared I2C library: the handlers of the I2C contract (contracts/i2c.gr).
 * See i2c-controller.h.
 *
 * The read buffer is mapped before the transaction and the driver writes the
 * read bytes straight into it, so they are not copied once more. Written
 * bytes come inside the call.
 */

#include <ctt_i2c_service_server.h>
#include <ddk/service-caller.h>
#include <ddk/utils.h>
#include <gracht/server.h>
#include <os/convert/grants.h>
#include <stdatomic.h>

#include <ddk/i2c/i2c-controller.h>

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

// Whether the module serves the contract.
enum __ServiceState {
    __SERVICE_UNREGISTERED = 0,
    __SERVICE_REGISTERED
};

static _Atomic(enum __OnceLog) g_mapLog = __ONCE_NOT_LOGGED;
static _Atomic(enum __OnceLog) g_answerLog = __ONCE_NOT_LOGGED;
static enum __ServiceState     g_service = __SERVICE_UNREGISTERED;
static const char*             g_logTag = "i2c";

const char*
I2CLogTag(void)
{
    return g_logTag;
}

// Adds a message to a transfer and checks it against the contract's limits.
// The sums can't overflow, as each length is held against what is left of its
// limit. Source and Target follow in __AttachData, once the whole call has
// been checked.
static oserr_t
__AddMessage(
    _InOut_ I2CTransfer_t*         transfer,
    _In_    uint32_t               address,
    _In_    enum ctt_i2c_direction direction,
    _In_    uint32_t               length)
{
    I2CMessage_t* message;
    uint32_t*     sum;
    uint32_t      limit;

    if (transfer->Count == CTT_I2C_LIMIT_MESSAGES) {
        return OS_EINVALPARAMS;
    }

    if (address < __ADDRESS_FIRST || address > __ADDRESS_LAST) {
        return OS_EINVALPARAMS;
    }

    switch (direction) {
        case CTT_I2C_DIRECTION_WRITE:
            sum = &transfer->WriteLength;
            limit = CTT_I2C_LIMIT_WRITE_BYTES;
            break;
        case CTT_I2C_DIRECTION_READ:
            sum = &transfer->ReadLength;
            limit = CTT_I2C_LIMIT_READ_BYTES;
            break;
        default:
            return OS_EINVALPARAMS;
    }

    if (length == 0 || length > limit - *sum) {
        return OS_EINVALPARAMS;
    }

    message = &transfer->Messages[transfer->Count++];
    message->Address = address;
    message->Direction = direction;
    message->Length = length;
    *sum += length;
    return OS_EOK;
}

// Gives each message its place: the writes follow each other in writeData, and
// the reads in readData.
static void
__AttachData(
    _InOut_ I2CTransfer_t* transfer,
    _In_    const uint8_t* writeData,
    _In_    uint8_t*       readData)
{
    uint32_t written = 0;
    uint32_t read = 0;
    uint32_t i;

    for (i = 0; i < transfer->Count; i++) {
        I2CMessage_t* message = &transfer->Messages[i];

        if (message->Direction == CTT_I2C_DIRECTION_READ) {
            message->Target = readData + read;
            read += message->Length;
        } else {
            message->Source = writeData + written;
            written += message->Length;
        }
    }
}

// Adds up the bytes that the messages of one direction moved.
static uint32_t
__SumMoved(
    _In_ const I2CTransfer_t*   transfer,
    _In_ enum ctt_i2c_direction direction)
{
    uint32_t sum = 0;
    uint32_t i;

    for (i = 0; i < transfer->Count; i++) {
        if (transfer->Messages[i].Direction == direction) {
            sum += transfer->Messages[i].Moved;
        }
    }
    return sum;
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

// Runs a call whose messages have been added to transfer. Both calls of the
// contract come through here.
static oserr_t
__RunCall(
    _In_    const struct gracht_message*   message,
    _In_    uuid_t                         deviceId,
    _InOut_ I2CTransfer_t*                 transfer,
    _In_    const uint8_t*                 writeData,
    _In_    uint32_t                       writeLength,
    _In_    const struct sys_shm_transfer* readBuffer)
{
    OSHandle_t mapping;
    uint8_t*   readData = NULL;
    oserr_t    status;

    if (transfer->Count == 0 || transfer->WriteLength != writeLength) {
        return OS_EINVALPARAMS;
    }

    if (transfer->ReadLength != 0) {
        status = __MapReadBuffer(readBuffer, transfer->ReadLength, &mapping);
        if (status != OS_EOK) {
            if (atomic_exchange(&g_mapLog, __ONCE_LOGGED) == __ONCE_NOT_LOGGED) {
                ERROR("%s %u: mapping the client's read buffer failed (%u), later failures are not logged",
                      g_logTag, deviceId, status);
            }
            return status;
        }
        readData = SHMBuffer(&mapping);
    }

    transfer->Caller = __CallerOf(message);
    __AttachData(transfer, writeData, readData);
    status = I2CControllerRun(deviceId, transfer);

    // The controller is done with the buffer when the transfer returns, also
    // after a timeout: the driver stopped its command first.
    if (transfer->ReadLength != 0) {
        OSHandleDestroy(&mapping);
    }
    return status;
}

// Logs the first answer that could not be sent. 0 is a sent one.
static void
__LogUnsentAnswer(
    _In_ uuid_t deviceId,
    _In_ int    result)
{
    if (result != 0 && atomic_exchange(&g_answerLog, __ONCE_LOGGED) == __ONCE_NOT_LOGGED) {
        ERROR("%s %u: sending the transfer answer failed (%i), later failures are not logged",
              g_logTag, deviceId, result);
    }
}

// The write and the read of a transfer call, as a list of up to two messages.
static oserr_t
__AddWriteAndRead(
    _InOut_ I2CTransfer_t* transfer,
    _In_    uint32_t       address,
    _In_    uint32_t       writeLength,
    _In_    uint32_t       readLength)
{
    oserr_t status = OS_EOK;

    if (writeLength != 0) {
        status = __AddMessage(transfer, address, CTT_I2C_DIRECTION_WRITE, writeLength);
    }
    if (status == OS_EOK && readLength != 0) {
        status = __AddMessage(transfer, address, CTT_I2C_DIRECTION_READ, readLength);
    }
    return status;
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
    I2CTransfer_t transfer = { .Status = CTT_I2C_STATUS_SUCCESS };
    oserr_t       status;
    int           result;

    status = __AddWriteAndRead(&transfer, address, writeData_count, readLength);
    if (status == OS_EOK) {
        status = __RunCall(message, deviceId, &transfer, writeData, writeData_count, readBuffer);
    }

    result = ctt_i2c_transfer_response(
        message,
        status,
        transfer.Status,
        __SumMoved(&transfer, CTT_I2C_DIRECTION_WRITE),
        __SumMoved(&transfer, CTT_I2C_DIRECTION_READ)
    );
    __LogUnsentAnswer(deviceId, result);
}

void
ctt_i2c_transfer_list_invocation(
    _In_ struct gracht_message*         message,
    _In_ const uuid_t                   deviceId,
    _In_ const struct ctt_i2c_message*  messages,
    _In_ const uint32_t                 messages_count,
    _In_ const uint8_t*                 writeData,
    _In_ const uint32_t                 writeData_count,
    _In_ const struct sys_shm_transfer* readBuffer)
{
    I2CTransfer_t transfer = { .Status = CTT_I2C_STATUS_SUCCESS };
    uint32_t      i;
    oserr_t       status = OS_EOK;
    int           result;

    for (i = 0; i < messages_count && status == OS_EOK; i++) {
        status = __AddMessage(&transfer, messages[i].address, messages[i].direction, messages[i].length);
    }
    if (status == OS_EOK) {
        status = __RunCall(message, deviceId, &transfer, writeData, writeData_count, readBuffer);
    }

    result = ctt_i2c_transfer_list_response(
        message,
        status,
        transfer.Status,
        transfer.Completed,
        __SumMoved(&transfer, CTT_I2C_DIRECTION_WRITE),
        __SumMoved(&transfer, CTT_I2C_DIRECTION_READ)
    );
    __LogUnsentAnswer(deviceId, result);
}

oserr_t
I2CServiceRegister(
    _In_ const char* logTag)
{
    int result;

    if (g_service == __SERVICE_REGISTERED) {
        return OS_EOK;
    }

    g_logTag = logTag;
    I2CControllersInitialize();
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_i2c_server_protocol);
    if (result) {
        ERROR("%s: registering the I2C protocol failed: %i", g_logTag, result);
        return OS_EUNKNOWN;
    }
    g_service = __SERVICE_REGISTERED;
    return OS_EOK;
}
