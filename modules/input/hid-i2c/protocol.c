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
 * I2C HID protocol: the HID descriptor, SET_POWER, RESET, the report
 * descriptor and the input reports, as Microsoft's "HID over I2C" 1.00
 * defines them.
 *
 * On the bus:
 * - A register read writes the 16-bit register, low byte first, then reads
 *   after a repeated START. The HID descriptor (30 bytes) and the report
 *   descriptor are read this way.
 * - A command writes the command register, then one byte with the
 *   command's argument in its low bits (the power state for SET_POWER, 0 for
 *   RESET), then the opcode.
 * - An input report is a plain read of MaxInputLength bytes, without a
 *   register write first. The first two bytes are the report's length,
 *   these two included. Then come the report bytes, which start with the
 *   report ID when the report descriptor uses IDs. The HID core reads the ID.
 *
 * Reading until "no report" (I10 as changed on 2026-12-14): the device
 * holds its pin asserted while it has a report. With an edge line only the
 * change to asserted gives an interrupt, so after each interrupt the driver
 * reads reports until the device answers with a length of 0. A device lets
 * its pin go once its last report is read, so by the time it answers "no
 * report" its pin is no longer asserted, and its next report asserts the pin
 * again: a new edge and a new interrupt. A report that comes while the
 * driver still reads keeps the pin asserted without a new edge, but the
 * driver reads it before it gets the "no report".
 *
 * A round that ends any other way, at its read limit or after reads that
 * failed on the bus, leaves a device that still has a report with its pin
 * asserted, and no new edge comes for it. The worker then starts more
 * rounds itself, after a pause and a bounded number of times
 * (I2C_HID_RETRY_ROUNDS in i2c-hid.h, the worker in device.c).
 */

#include <os/syslog.h>
#include <os/usched/job.h>
#include <os/usched/usched.h>
#include <stdio.h>
#include <string.h>

#include "i2c-hid.h"

// Pause values after powering on
#define __POWER_RETRY_PAUSE_US 500U
#define __POWER_ON_PAUSE_US    60000U

// Length of a register write and of a command.
#define __REGISTER_BYTES 2U
#define __COMMAND_BYTES  4U

static uint16_t
__Read16(
    _In_ const uint8_t* bytes)
{
    return (uint16_t)(bytes[0] | ((uint16_t)bytes[1] << 8));
}

static void
__Write16(
    _Out_ uint8_t* bytes,
    _In_  uint16_t value)
{
    bytes[0] = (uint8_t)(value & 0xFFU);
    bytes[1] = (uint8_t)(value >> 8);
}

void
I2CHidDescriptorDecode(
    _In_  const uint8_t*      bytes,
    _Out_ I2CHidDescriptor_t* descriptor)
{
    descriptor->Length = __Read16(&bytes[0]);
    descriptor->Version = __Read16(&bytes[2]);
    descriptor->ReportDescriptorLength = __Read16(&bytes[4]);
    descriptor->ReportDescriptorRegister = __Read16(&bytes[6]);
    descriptor->InputRegister = __Read16(&bytes[8]);
    descriptor->MaxInputLength = __Read16(&bytes[10]);
    descriptor->OutputRegister = __Read16(&bytes[12]);
    descriptor->MaxOutputLength = __Read16(&bytes[14]);
    descriptor->CommandRegister = __Read16(&bytes[16]);
    descriptor->DataRegister = __Read16(&bytes[18]);
    descriptor->VendorId = __Read16(&bytes[20]);
    descriptor->ProductId = __Read16(&bytes[22]);
    descriptor->VersionId = __Read16(&bytes[24]);
}

enum I2CHidDescriptorCheck
I2CHidDescriptorCheck(
    _In_ const I2CHidDescriptor_t* descriptor)
{
    if (descriptor->Length != I2C_HID_DESCRIPTOR_LENGTH) {
        return I2C_HID_DESCRIPTOR_BAD_LENGTH;
    }

    if (descriptor->Version != I2C_HID_VERSION) {
        return I2C_HID_DESCRIPTOR_BAD_VERSION;
    }

    if (descriptor->ReportDescriptorLength == 0 || descriptor->ReportDescriptorLength > CTT_I2C_LIMIT_READ_BYTES) {
        return I2C_HID_DESCRIPTOR_BAD_REPORT_DESCRIPTOR;
    }

    // An input report is read whole in one read, and must at least hold its
    // length field.
    if (descriptor->MaxInputLength < I2C_HID_LENGTH_FIELD || descriptor->MaxInputLength > CTT_I2C_LIMIT_READ_BYTES) {
        return I2C_HID_DESCRIPTOR_BAD_INPUT_LENGTH;
    }
    return I2C_HID_DESCRIPTOR_GOOD;
}

void
I2CHidLogStepFailure(
    _In_ I2CHidDevice_t*          device,
    _In_ const char*              step,
    _In_ const I2CHidBusResult_t* result)
{
    char reason[192];

    I2CHidBusDescribe(&device->Bus, result, reason, sizeof(reason));
    ERROR("HID %u: %s: %s failed: %s", device->DeviceId, device->Name, step, reason);
}

oserr_t
I2CHidReadHidDescriptor(
    _InOut_ I2CHidDevice_t* device)
{
    I2CHidDescriptor_t* descriptor = &device->Descriptor;
    I2CHidBusResult_t   result;
    uint8_t             request[__REGISTER_BYTES];
    char                step[64];
    oserr_t             status;

    snprintf(step, sizeof(step), "reading the HID descriptor at register 0x%x", device->DescriptorRegister);
    __Write16(request, device->DescriptorRegister);
    status = I2CHidBusTransfer(&device->Bus, request, sizeof(request), I2C_HID_DESCRIPTOR_LENGTH, &result);
    if (status != OS_EOK) {
        I2CHidLogStepFailure(device, step, &result);
        return status;
    }

    I2CHidDescriptorDecode(I2CHidBusData(&device->Bus), descriptor);
    switch (I2CHidDescriptorCheck(descriptor)) {
        case I2C_HID_DESCRIPTOR_BAD_LENGTH:
            ERROR("HID %u: %s: %s failed: its length field is %u, not %u",
                  device->DeviceId, device->Name, step, descriptor->Length, I2C_HID_DESCRIPTOR_LENGTH);
            return OS_EPROTOCOL;
        case I2C_HID_DESCRIPTOR_BAD_VERSION:
            ERROR("HID %u: %s: %s failed: version 0x%04x, the driver knows 0x%04x",
                  device->DeviceId, device->Name, step, descriptor->Version, I2C_HID_VERSION);
            return OS_EPROTOCOL;
        case I2C_HID_DESCRIPTOR_BAD_REPORT_DESCRIPTOR:
            ERROR("HID %u: %s: %s failed: a report descriptor of %u bytes, the driver takes 1 to %u",
                  device->DeviceId, device->Name, step, descriptor->ReportDescriptorLength,
                  CTT_I2C_LIMIT_READ_BYTES);
            return OS_EPROTOCOL;
        case I2C_HID_DESCRIPTOR_BAD_INPUT_LENGTH:
            ERROR("HID %u: %s: %s failed: input reports of up to %u bytes, the driver takes %u to %u",
                  device->DeviceId, device->Name, step, descriptor->MaxInputLength, I2C_HID_LENGTH_FIELD,
                  CTT_I2C_LIMIT_READ_BYTES);
            return OS_EPROTOCOL;
        default:
            break;
    }

    // From here on every line of the device names its vendor and product.
    snprintf(device->Name, sizeof(device->Name), "%s %04x:%04x", device->Path, descriptor->VendorId,
             descriptor->ProductId);
    return OS_EOK;
}

// Sends one command: the command register, the argument byte, the opcode.
static oserr_t
__SendCommand(
    _InOut_ I2CHidDevice_t*    device,
    _In_    uint8_t            argument,
    _In_    uint8_t            opcode,
    _Out_   I2CHidBusResult_t* result)
{
    uint8_t command[__COMMAND_BYTES];

    __Write16(command, device->Descriptor.CommandRegister);
    command[2] = argument;
    command[3] = opcode;
    return I2CHidBusTransfer(&device->Bus, command, sizeof(command), 0, result);
}

oserr_t
I2CHidSetPower(
    _InOut_ I2CHidDevice_t*    device,
    _In_    uint8_t            state,
    _Out_   I2CHidBusResult_t* result)
{
    oserr_t status;

    status = __SendCommand(device, state, I2C_HID_OPCODE_SET_POWER, result);
    if (status != OS_EOK && state == I2C_HID_POWER_ON && result->Call == I2C_HID_CALL_ANSWERED &&
        result->Answer == OS_EOK) {
        // A sleeping device may miss the first command after a quiet bus.
        (void)usched_job_sleep_us(__POWER_RETRY_PAUSE_US);
        status = __SendCommand(device, state, I2C_HID_OPCODE_SET_POWER, result);
    }

    if (status == OS_EOK && state == I2C_HID_POWER_ON) {
        (void)usched_job_sleep_us(__POWER_ON_PAUSE_US);
    }
    return status;
}

oserr_t
I2CHidReset(
    _InOut_ I2CHidDevice_t*      device,
    _Out_   enum I2CHidResetEnd* end)
{
    I2CHidBusResult_t  result;
    enum I2CHidReadEnd readEnd;
    struct timespec    deadline;
    oserr_t            status;

    // Only an interrupt after the RESET counts as its answer. A level line that
    // fired already is masked, and would not fire for the answer. So the
    // device gets the read of that interrupt first, as in Linux.
    if (I2CHidDeviceClearInterrupts(device) && device->Interrupt.Trigger == I2C_HID_LINE_LEVEL) {
        readEnd = I2CHidReadReports(device, I2C_HID_REPORTS_DROP);
        I2CHidDeviceFinishInterrupt(device, readEnd);
    }
    status = __SendCommand(device, 0, I2C_HID_OPCODE_RESET, &result);
    if (status != OS_EOK) {
        I2CHidLogStepFailure(device, "RESET", &result);
        return status;
    }

    if (usched_deadline_after_us((uint64_t)I2C_HID_RESET_LIMIT_MS * 1000U, &deadline) != 0) {
        ERROR("HID %u: %s: reading the monotonic clock for the reset failed", device->DeviceId, device->Name);
        return OS_EUNKNOWN;
    }

    // The device answers the reset by asserting its pin with a report of
    // length 0. A report before that, a round that reaches its limit, or
    // reads that fail while the device resets, just mean the wait goes on
    // until the next interrupt.
    while (1) {
        status = I2CHidDeviceWaitInterrupt(device, &deadline);
        if (status == OS_ECANCELLED) {
            *end = I2C_HID_RESET_STOPPED;
            return OS_EOK;
        }
        if (status == OS_ETIMEOUT) {
            break;
        }
        if (status != OS_EOK) {
            return status;
        }

        readEnd = I2CHidReadReports(device, I2C_HID_REPORTS_DROP);
        I2CHidDeviceFinishInterrupt(device, readEnd);
        switch (readEnd) {
            case I2C_HID_READ_EMPTY:
                *end = I2C_HID_RESET_ACKNOWLEDGED;
                return OS_EOK;
            case I2C_HID_READ_STOPPED:
                *end = I2C_HID_RESET_STOPPED;
                return OS_EOK;
            case I2C_HID_READ_BUFFER_LOST:
                *end = I2C_HID_RESET_BUFFER_LOST;
                return OS_EOK;
            case I2C_HID_READ_ONE:
            case I2C_HID_READ_LIMIT:
            case I2C_HID_READ_FAILED:
                break;
        }
    }

    // Linux warns after the same 1000 ms and goes on ("device did not ack
    // reset within 1000 ms").
    WARNING("HID %u: %s: no interrupt with the reset report within %u ms, going on without it",
            device->DeviceId, device->Name, I2C_HID_RESET_LIMIT_MS);

    // A level line fires for every report the device still has, so nothing is
    // read without an interrupt.
    if (device->Interrupt.Trigger == I2C_HID_LINE_LEVEL) {
        *end = I2C_HID_RESET_TIMED_OUT;
        return OS_EOK;
    }

    // On an edge line the reports are read once more: a device whose pin was
    // asserted before the interrupt was turned on gave no edge, and this read
    // empties it, so its next report gives one. Such a device always costs the
    // whole wait.
    switch (I2CHidReadReports(device, I2C_HID_REPORTS_DROP)) {
        case I2C_HID_READ_STOPPED:
            *end = I2C_HID_RESET_STOPPED;
            break;
        case I2C_HID_READ_BUFFER_LOST:
            *end = I2C_HID_RESET_BUFFER_LOST;
            break;
        default:
            // A device that still holds reports gets more rounds from the
            // worker once it runs.
            *end = I2C_HID_RESET_TIMED_OUT;
            break;
    }
    return OS_EOK;
}

oserr_t
I2CHidReadReportDescriptor(
    _InOut_ I2CHidDevice_t* device,
    _Out_   const uint8_t** bytes)
{
    I2CHidBusResult_t result;
    uint8_t           request[__REGISTER_BYTES];
    char              step[96];
    oserr_t           status;

    snprintf(step, sizeof(step), "reading the report descriptor (%u bytes at register 0x%x)",
             device->Descriptor.ReportDescriptorLength, device->Descriptor.ReportDescriptorRegister);
    __Write16(request, device->Descriptor.ReportDescriptorRegister);
    status = I2CHidBusTransfer(
        &device->Bus,
        request,
        sizeof(request),
        device->Descriptor.ReportDescriptorLength,
        &result
    );
    if (status != OS_EOK) {
        I2CHidLogStepFailure(device, step, &result);
        return status;
    }
    *bytes = I2CHidBusData(&device->Bus);
    return OS_EOK;
}

// Counts a read that did not finish. The first one of a running device is
// logged, later ones only counted.
static void
__CountFailedRead(
    _InOut_ I2CHidDevice_t*          device,
    _In_    const I2CHidBusResult_t* result,
    _In_    enum I2CHidReportUse     use)
{
    char reason[192];

    if (use != I2C_HID_REPORTS_DELIVER) {
        TRACE("HID %u: %s: a read during the reset failed (%u, status %u)", device->DeviceId, device->Name,
              result->Call, result->Status);
        return;
    }

    device->Faults.FailedReads++;
    if (device->Faults.FailedReadLog == I2C_HID_FAULT_NOT_LOGGED) {
        I2CHidBusDescribe(&device->Bus, result, reason, sizeof(reason));
        WARNING("HID %u: %s: reading an input report failed: %s (later failures are only counted)",
                device->DeviceId, device->Name, reason);
        device->Faults.FailedReadLog = I2C_HID_FAULT_LOGGED;
    }
}

// Counts a report whose length field does not fit the read: shorter than
// the field itself, or longer than the bytes read. The first one of a
// running device is logged, later ones only counted.
static void
__CountBadReport(
    _InOut_ I2CHidDevice_t*      device,
    _In_    uint32_t             length,
    _In_    enum I2CHidReportUse use)
{
    if (use != I2C_HID_REPORTS_DELIVER) {
        TRACE("HID %u: %s: a report of length %u during the reset", device->DeviceId, device->Name, length);
        return;
    }

    device->Faults.BadReports++;
    if (device->Faults.BadReportLog == I2C_HID_FAULT_NOT_LOGGED) {
        WARNING("HID %u: %s: a report of length %u does not fit the %u bytes read, it was dropped "
                "(later bad reports are only counted)", device->DeviceId, device->Name, length,
                device->Descriptor.MaxInputLength);
        device->Faults.BadReportLog = I2C_HID_FAULT_LOGGED;
    }
}

// Counts a round that ended without "no report". The worker starts more
// rounds (device.c) and logs the one line when the device's input stops.
static void
__CountRoundEnd(
    _InOut_ I2CHidDevice_t*      device,
    _In_    enum I2CHidReadEnd   end,
    _In_    enum I2CHidReportUse use)
{
    if (use != I2C_HID_REPORTS_DELIVER) {
        TRACE("HID %u: %s: a round during the reset ended without \"no report\" (%u)", device->DeviceId,
              device->Name, end);
        return;
    }

    if (end == I2C_HID_READ_LIMIT) {
        device->Faults.LimitHits++;
    } else {
        device->Faults.FailedRounds++;
    }
}

enum I2CHidReadEnd
I2CHidReadReports(
    _InOut_ I2CHidDevice_t*      device,
    _In_    enum I2CHidReportUse use)
{
    I2CHidBusResult_t result;
    const uint8_t*    data;
    int               isLevel = device->Interrupt.Trigger == I2C_HID_LINE_LEVEL;
    uint32_t          readLimit = isLevel ? 1U : I2C_HID_READS_PER_INTERRUPT;
    uint32_t          failedLimit = isLevel ? 1U : I2C_HID_FAILED_READS_IN_A_ROW;
    uint32_t          readLength = device->Descriptor.MaxInputLength;
    uint32_t          failedInARow = 0;
    uint32_t          length;
    uint32_t          reads;
    oserr_t           status;

    for (reads = 0; reads < readLimit; reads++) {
        if (I2CHidDeviceIsStopping(device)) {
            return I2C_HID_READ_STOPPED;
        }

        // A lost buffer ends every later read the same way, so it ends the
        // round at once.
        status = I2CHidBusTransfer(&device->Bus, NULL, 0, readLength, &result);
        if (status != OS_EOK) {
            __CountFailedRead(device, &result, use);
            if (status == OS_EBUSY) {
                return I2C_HID_READ_BUFFER_LOST;
            }
            failedInARow++;
            if (failedInARow >= failedLimit) {
                __CountRoundEnd(device, I2C_HID_READ_FAILED, use);
                return I2C_HID_READ_FAILED;
            }
            continue;
        }
        failedInARow = 0;

        // Length 0 is the device's "no report": its pin is no longer
        // asserted, and its next report gives a new interrupt.
        data = I2CHidBusData(&device->Bus);
        length = __Read16(data);
        if (length == 0) {
            return I2C_HID_READ_EMPTY;
        }

        if (length < I2C_HID_LENGTH_FIELD || length > readLength) {
            __CountBadReport(device, length, use);
            continue;
        }

        // A report of only its length field has no bytes for the HID core.
        // Reports during the reset come before the report descriptor.
        if (length == I2C_HID_LENGTH_FIELD || use != I2C_HID_REPORTS_DELIVER) {
            continue;
        }

        // The core logs the first report of the device. A report it can't
        // use would fail the same way every time, so that is only traced.
        status = HIDStateHandleReport(&device->State, data + I2C_HID_LENGTH_FIELD, length - I2C_HID_LENGTH_FIELD);
        if (status != OS_EOK) {
            TRACE("HID %u: a report of %u bytes was not handled: %u", device->DeviceId, length, status);
        }
    }

    if (isLevel) {
        return I2C_HID_READ_ONE;
    }
    __CountRoundEnd(device, I2C_HID_READ_LIMIT, use);
    return I2C_HID_READ_LIMIT;
}
