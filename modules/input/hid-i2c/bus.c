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
 * I2C HID bus: the calls to the I2C controller's driver (contracts/i2c.gr,
 * decision I5 of docs/acpi-input-design.md). The driver calls the controller's
 * driver directly, the way the USB HID driver calls the USB host controller
 * driver. deviced is not on the path of a transfer.
 *
 * Each device has one shared memory buffer of CTT_I2C_LIMIT_READ_BYTES and
 * one grant for it, made at start and kept until stop. The controller's
 * driver writes the read bytes straight into it, so a report is not copied
 * on its way from the controller to the HID core. Written bytes travel
 * inside the call.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_shm_transfer.h>
#include <internal/_utils.h>
#include <stdio.h>

#include <ctt_i2c_service_client.h>

#include "i2c-hid.h"

// The longest wait for the controller driver's answer, in milliseconds. The
// controller's driver ends every transaction itself: a message of 4096 bytes
// at 400 kHz may take 10 times its 92 ms on the wire, the write before it
// as long, and a command that has to be stopped one second for the cancel
// and one for the abort. Ten seconds is past all of that together, so a
// wait that runs out means the controller's driver no longer answers.
#define __ANSWER_LIMIT_MS 10000U

oserr_t
I2CHidBusOpen(
    _InOut_ I2CHidBus_t* bus)
{
    oserr_t status;

    // The controller's driver maps the buffer for reading and writing, so
    // the grant allows both.
    status = __SHMTransferAllocate(
        CTT_I2C_LIMIT_READ_BYTES,
        GrantTokenScopeRead | GrantTokenScopeWrite,
        &bus->Buffer,
        &bus->Transfer
    );
    if (status != OS_EOK) {
        return status;
    }

    status = __ToSysSHMTransfer(&bus->Transfer, &bus->Wire);
    if (status != OS_EOK) {
        bus->BufferState = I2C_HID_BUFFER_ABANDONED;
        I2CHidBusClose(bus);
        return status;
    }
    bus->BufferState = I2C_HID_BUFFER_READY;
    return OS_EOK;
}

void
I2CHidBusClose(
    _InOut_ I2CHidBus_t* bus)
{
    oserr_t status;

    if (bus->BufferState == I2C_HID_BUFFER_NONE) {
        return;
    }

    // Revoking stops new imports of the buffer. A controller driver that
    // still has it mapped after a lost answer keeps its own mapping, so the
    // memory stays valid for it. Neither failure can be undone here: the
    // buffer is not used again either way, so both are only logged.
    status = OSGrantTokenRevoke(bus->Transfer.Token.ControlHandleID);
    if (status != OS_EOK) {
        WARNING("i2c-hid: revoking the grant of the read buffer on %s failed: %u", bus->Controller, status);
    }

    status = OSHandleRelease(&bus->Buffer);
    if (status != OS_EOK) {
        WARNING("i2c-hid: releasing the read buffer on %s failed: %u", bus->Controller, status);
    }
    bus->BufferState = I2C_HID_BUFFER_NONE;
}

uint8_t*
I2CHidBusData(
    _In_ I2CHidBus_t* bus)
{
    return SHMBuffer(&bus->Buffer);
}

// Waits for the answer of a call. A call whose answer did not come is
// abandoned, so the IPC client drops a late answer, and the read buffer is
// never used again, as the controller's driver may still write into it.
static enum I2CHidBusCall
__AwaitAnswer(
    _InOut_ I2CHidBus_t*                   bus,
    _In_    struct gracht_message_context* context)
{
    if (gracht_client_await_timeout(GetGrachtClient(), context, GRACHT_AWAIT_ASYNC, __ANSWER_LIMIT_MS) == 0) {
        return I2C_HID_CALL_ANSWERED;
    }

    // Any failure of the wait leaves the call open, so the buffer may still
    // be written. The abandon only stops a late answer from being read.
    if (gracht_client_abandon(GetGrachtClient(), context) != 0) {
        TRACE("i2c-hid: abandoning an unanswered transfer on %s failed: %i", bus->Controller, errno);
    }
    bus->BufferState = I2C_HID_BUFFER_ABANDONED;
    return I2C_HID_CALL_NO_ANSWER;
}

oserr_t
I2CHidBusTransfer(
    _InOut_ I2CHidBus_t*       bus,
    _In_    const uint8_t*     writeData,
    _In_    uint32_t           writeLength,
    _In_    uint32_t           readLength,
    _Out_   I2CHidBusResult_t* result)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(bus->ControllerDriver);
    uint32_t                 written = 0;
    int                      rpcStatus;

    result->Call = I2C_HID_CALL_ANSWERED;
    result->Answer = OS_EOK;
    result->Status = CTT_I2C_STATUS_SUCCESS;
    result->Read = 0;
    result->Expected = readLength;
    if (bus->BufferState != I2C_HID_BUFFER_READY) {
        result->Call = I2C_HID_CALL_BUFFER_LOST;
        return OS_EBUSY;
    }

    rpcStatus = ctt_i2c_transfer(
        GetGrachtClient(),
        &msg.base,
        bus->ControllerId,
        bus->Address,
        writeData,
        writeLength,
        readLength,
        &bus->Wire
    );
    if (rpcStatus != 0) {
        result->Call = I2C_HID_CALL_NOT_SENT;
        return OS_EPROTOCOL;
    }

    result->Call = __AwaitAnswer(bus, &msg.base);
    if (result->Call != I2C_HID_CALL_ANSWERED) {
        return OS_EBUSY;
    }

    // A read count past the request would make the caller read bytes the
    // controller never wrote.
    rpcStatus = ctt_i2c_transfer_result(
        GetGrachtClient(),
        &msg.base,
        &result->Answer,
        &result->Status,
        &written,
        &result->Read
    );
    if (rpcStatus != 0 || result->Read > readLength) {
        result->Call = I2C_HID_CALL_BAD_ANSWER;
        result->Read = 0;
        return OS_EPROTOCOL;
    }

    if (result->Answer != OS_EOK) {
        return result->Answer;
    }

    // The transaction reached the bus. It only counts when every byte was
    // moved.
    if (result->Status != CTT_I2C_STATUS_SUCCESS || result->Read != readLength) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

static const char*
__StatusText(
    _In_ enum ctt_i2c_status status)
{
    switch (status) {
        case CTT_I2C_STATUS_DATA_NACK: return "the device refused a written byte (NACK on data)";
        case CTT_I2C_STATUS_TIMEOUT: return "the transaction timed out on the bus, the device may hold the clock low";
        case CTT_I2C_STATUS_BUS_ERROR: return "bus error";
        case CTT_I2C_STATUS_ARBITRATION_LOST: return "arbitration lost, the clock line could not be driven";
        default: return "unknown status";
    }
}

void
I2CHidBusDescribe(
    _In_  const I2CHidBus_t*       bus,
    _In_  const I2CHidBusResult_t* result,
    _Out_ char*                    text,
    _In_  size_t                   size)
{
    switch (result->Call) {
        case I2C_HID_CALL_BUFFER_LOST:
            snprintf(text, size, "an earlier transfer on %s was never answered, the driver makes no more transfers",
                     bus->Controller);
            return;
        case I2C_HID_CALL_NOT_SENT:
            snprintf(text, size, "the call to the driver of %s could not be sent", bus->Controller);
            return;
        case I2C_HID_CALL_NO_ANSWER:
            snprintf(text, size, "the driver of %s did not answer within %u ms, the driver makes no more transfers",
                     bus->Controller, __ANSWER_LIMIT_MS);
            return;
        case I2C_HID_CALL_BAD_ANSWER:
            snprintf(text, size, "the answer of the driver of %s could not be read", bus->Controller);
            return;
        default:
            break;
    }

    switch (result->Answer) {
        case OS_EOK:
            break;
        case OS_ETIMEOUT:
            snprintf(text, size, "the setup of %s still waits for its bus", bus->Controller);
            return;
        case OS_ENOENT:
            snprintf(text, size, "the driver of %s does not serve it any more", bus->Controller);
            return;
        case OS_ENOTSUPPORTED:
            snprintf(text, size, "%s can't be used, its driver logged why", bus->Controller);
            return;
        case OS_ECANCELLED:
            snprintf(text, size, "%s is stopping", bus->Controller);
            return;
        case OS_EDEVFAULT:
            snprintf(text, size, "%s did not stop a command, its driver refuses its transfers", bus->Controller);
            return;
        default:
            snprintf(text, size, "the driver of %s refused the transfer (%u)", bus->Controller, result->Answer);
            return;
    }

    if (result->Status == CTT_I2C_STATUS_ADDRESS_NACK) {
        snprintf(text, size, "no answer at address 0x%x on %s (NACK on the address: no device answers at that address)",
                 bus->Address, bus->Controller);
    } else if (result->Status != CTT_I2C_STATUS_SUCCESS) {
        snprintf(text, size, "%s at address 0x%x on %s", __StatusText(result->Status), bus->Address,
                 bus->Controller);
    } else {
        snprintf(text, size, "only %u of %u bytes were read", result->Read, result->Expected);
    }
}
