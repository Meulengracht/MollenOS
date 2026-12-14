/**
 * Copyright 2023, Philip Meulengracht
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
 *
 * Mass Storage Device Driver (Generic)
 */

//#define __TRACE
#define __need_minmax
#include "msd.h"
#include <ddk/storage-transfer.h>
#include <os/handle.h>
#include <ddk/utils.h>
#include <os/handle.h>
#include <os/shm.h>
#include <threads.h>
#include <stdio.h>
#include <string.h>

#include <ctt_driver_service_server.h>
#include <ctt_storage_service_server.h>

// Sense data response codes. Fixed format sense data uses 0x70 (current
// error) and 0x71 (deferred error). Descriptor format uses 0x72 and 0x73.
#define __SENSE_FIXED_CURRENT       0x70
#define __SENSE_FIXED_DEFERRED      0x71
#define __SENSE_DESCRIPTOR_CURRENT  0x72
#define __SENSE_DESCRIPTOR_DEFERRED 0x73

// Sense key of a command the device does not take, for example an opcode it
// does not implement (additional sense code 0x20).
#define __SENSE_KEY_ILLEGAL_REQUEST 0x5

// Sense key of a unit that cannot be used yet. The additional sense code
// tells why: 0x04 with qualifier 0x01 means the unit is becoming ready (for
// example while a disk spins up), and 0x3A means there is no medium in the
// drive (any qualifier).
#define __SENSE_KEY_NOT_READY            0x2
#define __SENSE_CODE_NOT_READY           0x04
#define __SENSE_QUALIFIER_BECOMING_READY 0x01
#define __SENSE_CODE_MEDIUM_NOT_PRESENT  0x3A

// Sense key the device reports once after a reset, or after its medium may
// have changed. The command itself was not wrong and can be sent again.
#define __SENSE_KEY_UNIT_ATTENTION 0x6

// A command during the device start is sent at most this many times. A unit
// that is becoming ready is given 100 ms between two tries, so it has about
// three seconds. A unit attention is answered with a new try at once.
#define __START_TRIES          30
#define __START_RETRY_DELAY_MS 100

// Floppy drives on the CB and CBI transports are asked for sense data at
// most this many times, with the same delay between two tries.
#define __UFI_READY_TRIES 3

extern MSDOperations_t BulkOperations;
extern MSDOperations_t UfiOperations;
static const MSDOperations_t* g_protocolOperations[ProtocolCount] = {
    NULL,
    &UfiOperations,
    &UfiOperations,
    &BulkOperations
};

const char* g_senseKeys[] = {
    "No Sense",
    "Recovered Error - last command completed with some recovery action",
    "Not Ready - logical unit addressed cannot be accessed",
    "Medium Error - command terminated with a non-recovered error condition",
    "Hardware Error",
    "Illegal Request - illegal parameter in the command descriptor block",
    "Unit Attention - disc drive may have been reset.",
    "Data Protect - command read/write on a protected block",
    "Undefined",
    "Firmware Error",
    "Undefined",
    "Aborted Command - disc drive aborted the command",
    "Equal - SEARCH DATA command has satisfied an equal comparison",
    "Volume Overflow - buffered peripheral device has reached the end of medium partition",
    "Miscompare - source data did not match the data read from the medium",
    "Undefined"
};

uint32_t rev32(uint32_t dword)
{
    return ((dword >> 24) & 0x000000FF) 
        | ((dword >> 8) & 0x0000FF00) 
        | ((dword << 8) & 0x00FF0000) 
        | ((dword << 24) & 0xFF000000);
}

uint64_t rev64(uint64_t qword)
{
    uint64_t y;
    char* px = (char*)&qword;
    char* py = (char*)&y;
    for (int i = 0; i<sizeof(uint64_t); i++)
        py[i] = px[sizeof(uint64_t) - 1 - i];
    return y;
}

static void
__flipbuffer(
        _In_ uint8_t* buffer,
        _In_ size_t   length)
{
    size_t pairs = length / 2;
    size_t i;

    // Iterate pairs in string, and swap
    for (i = 0; i < pairs; i++) {
        uint8_t temp      = buffer[i * 2];
        buffer[i * 2]     = buffer[i * 2 + 1];
        buffer[i * 2 + 1] = temp;
    }

    // Zero terminate by trimming trailing spaces
    for (i = (length - 1); i > 0; i--) {
        if (buffer[i] != ' ' && buffer[i] != '\0') {
            i += 1;
            if (i < length) {
                buffer[i] = '\0';
            }
            break;
        }
    }
}

const char*
MSDCommandName(
        _In_ uint8_t scsiCommand)
{
    switch (scsiCommand) {
        case SCSI_TEST_UNIT_READY:  return "TEST UNIT READY";
        case SCSI_REQUEST_SENSE:    return "REQUEST SENSE";
        case SCSI_INQUIRY:          return "INQUIRY";
        case SCSI_READ_CAPACITY:    return "READ CAPACITY (10)";
        case SCSI_READ_CAPACITY_16: return "READ CAPACITY (16)";
        case SCSI_SYNC_CACHE:       return "SYNCHRONIZE CACHE";
        case SCSI_READ_6:           return "READ (6)";
        case SCSI_READ:             return "READ (10)";
        case SCSI_READ_12:          return "READ (12)";
        case SCSI_READ_16:          return "READ (16)";
        case SCSI_WRITE_6:          return "WRITE (6)";
        case SCSI_WRITE:            return "WRITE (10)";
        case SCSI_WRITE_12:         return "WRITE (12)";
        case SCSI_WRITE_16:         return "WRITE (16)";
        default:                    return "command";
    }
}

oserr_t
MSDTransferQueue(
        _In_  MSDDevice_t*          device,
        _In_  USBTransfer_t*        transfer,
        _Out_ enum USBTransferCode* transferCodeOut,
        _Out_ size_t*               bytesTransferredOut)
{
    return UsbTransferQueue(
            &device->Device->DeviceContext,
            transfer,
            device->TransferTimeoutMs,
            transferCodeOut,
            bytesTransferredOut
    );
}

// Short names of the transfer codes, in the order of enum USBTransferCode.
static const char* g_transferCodeNames[] = {
    "invalid",
    "success",
    "cancelled",
    "no bandwidth",
    "stall",
    "no response",
    "data toggle mismatch",
    "buffer error",
    "NAK",
    "babble",
    "timeout"
};

void
MSDTransferDescribe(
        _In_  MSDDevice_t*         device,
        _In_  oserr_t              oserr,
        _In_  enum USBTransferCode transferCode,
        _Out_ char*                buffer,
        _In_  size_t               size)
{
    unsigned int seconds = device->TransferTimeoutMs / 1000;

    if (oserr == OS_ETIMEOUT) {
        snprintf(buffer, size, "no answer from the controller within %u seconds, the transfer was cancelled",
                 seconds);
    } else if (oserr == OS_EINPROGRESS) {
        snprintf(buffer, size, "no answer from the controller within %u seconds, and the cancel was not "
                 "confirmed either (buffer kept out of use)", seconds);
    } else if (oserr != OS_EOK) {
        snprintf(buffer, size, "the transfer request failed (os error %u)", oserr);
    } else if ((size_t)transferCode < sizeof(g_transferCodeNames) / sizeof(g_transferCodeNames[0])) {
        snprintf(buffer, size, "%s (transfer code %u)", g_transferCodeNames[transferCode], transferCode);
    } else {
        snprintf(buffer, size, "transfer code %u", transferCode);
    }
}

// Returns a data buffer of a command to the pool. A buffer whose transfer the
// controller did not give back (OS_EINPROGRESS, see UsbTransferQueue) may
// still be written by the controller, so it is kept out of the pool for good.
static void
__FreeCommandBuffer(
        _In_ MSDDevice_t* device,
        _In_ uint8_t      scsiCommand,
        _In_ void*        buffer,
        _In_ oserr_t      commandStatus)
{
    oserr_t oserr;

    if (commandStatus == OS_EINPROGRESS) {
        TRACE("__FreeCommandBuffer: the %s buffer stays out of the pool", MSDCommandName(scsiCommand));
        return;
    }

    oserr = BufferPoolFree(UsbRetrievePool(), buffer);
    if (oserr != OS_EOK) {
        WARNING("MSD device %u: failed to free the %s buffer: %u",
                device->Descriptor.DeviceID, MSDCommandName(scsiCommand), oserr);
    }
}

oserr_t
MSDDeviceInitialize(
        _In_ MSDDevice_t* device)
{
    if (!g_protocolOperations[device->Protocol]) {
        ERROR("MSD device %u: the transport protocol of the interface is not supported",
              device->Device->Base.Id);
        return OS_ENOTSUPPORTED;
    }

    device->Operations = g_protocolOperations[device->Protocol];
    return device->Operations->Initialize(device);
}

oserr_t
MSDQueryMaximumLUNCount(
        _In_ MSDDevice_t* device)
{
    enum USBTransferCode transferCode;
    uint8_t              maxLuns;

    // Get Max LUNS is
    // 0xA1 | 0xFE | wIndex - Interface 
    // 1 Byte is expected back, values range between 0 - 15, 0-indexed
    transferCode = UsbExecutePacket(
            &device->Device->DeviceContext,
            USBPACKET_DIRECTION_IN | USBPACKET_DIRECTION_CLASS | USBPACKET_DIRECTION_INTERFACE,
            MSD_REQUEST_GET_MAX_LUN,
            0,
            0,
            (uint16_t)device->InterfaceId,
            1,
            &maxLuns
    );

    // If no multiple LUNS are supported, device may STALL it says in the usbmassbulk spec 
    // but that's ok, it's not a functional stall, only command stall
    if (transferCode == USBTRANSFERCODE_SUCCESS) {
        device->Descriptor.LUNCount = (size_t)(maxLuns & 0xF);
    } else {
        device->Descriptor.LUNCount = 0;
    }
    return OS_EOK;
}

// Whether the last bulk-only command ended with a valid CSW that reports a
// failed command. Only then does the device hold sense data for it. A phase
// error, a CSW with a bad signature or the tag of another command block, or
// a transfer error is not a rejected command. A device whose command or
// status block was kept out of use after a cancel has no valid CSW.
static bool
__CommandFailedInStatus(
        _In_ MSDDevice_t* device)
{
    const MsdCommandStatus_t* status = device->StatusBlock;

    if (status == NULL || device->CommandBlock == NULL) {
        return false;
    }
    return device->Protocol == ProtocolBulk &&
           status->Signature == MSD_CSW_OK_SIGNATURE &&
           status->Tag == device->CommandBlock->Tag &&
           status->Status == MSD_CSW_FAIL;
}

// The command block and the status block belong to the transport. When the
// controller does not give one of them back after a cancel (OS_EINPROGRESS),
// the transport keeps that block out of use. The caller's data buffer was
// not part of that transfer, so the caller sees a plain timeout.
static oserr_t
__TransportBlockResult(
        _In_ oserr_t oserr)
{
    return oserr == OS_EINPROGRESS ? OS_ETIMEOUT : oserr;
}

// Reads the status block after the data stage of a bulk-only command was
// stalled. The transport has cleared the stalled pipe already. The device
// stalls the data stage when it ends a command early, and the status block
// tells why. A status block that says the command passed does not make the
// missing data valid, so that case is reported as a STALL and logged.
static oserr_t
__GetStatusAfterStall(
        _In_  MSDDevice_t*          device,
        _In_  uint8_t               scsiCommand,
        _Out_ enum USBTransferCode* transferCodeOut)
{
    enum USBTransferCode transferCode;
    oserr_t              oserr;

    oserr = device->Operations->GetStatus(device, &transferCode);
    if (oserr != OS_EOK) {
        return __TransportBlockResult(oserr);
    }

    if (transferCode == USBTRANSFERCODE_SUCCESS) {
        ERROR("MSD device %u: %s data stage stalled, but its status block says the command passed",
              device->Descriptor.DeviceID, MSDCommandName(scsiCommand));
        transferCode = USBTRANSFERCODE_STALL;
    }
    *transferCodeOut = transferCode;
    return OS_EOK;
}

// Sends one command, moves its data and reads its status.
//
// Logging: when this returns with a failure, the failure has been logged
// already, by the transport or here. The one exception is a command that the
// device failed in a valid status block (__CommandFailedInStatus). That is
// a normal answer of the device, and nothing is logged for it. The caller
// decides what it means, and must send REQUEST SENSE next to read the
// reason.
static oserr_t
__ExecuteCommand(
        _In_ MSDDevice_t*           device,
        _In_ int                    direction,
        _In_ uint8_t                scsiCommand,
        _In_ uint64_t               sectorStart,
        _In_ uuid_t                 bufferHandle,
        _In_ size_t                 bufferOffset,
        _In_ size_t                 dataLength,
        _Out_ enum USBTransferCode* transferCodeOut)
{
    enum USBTransferCode transferCode;
    oserr_t              oserr;
    size_t               bytesLeft  = dataLength;
    int                  RetryCount = 3;

    TRACE("__ExecuteCommand(Direction %i, Command 0x%x, Start %u, Length %u)",
          direction, scsiCommand, LODWORD(sectorStart), dataLength);
    if (direction != STORAGE_OPERATION_READ && direction != STORAGE_OPERATION_WRITE) {
        ERROR("__ExecuteCommand: unsupported direction");
        return OS_EINVALPARAMS;
    }

    // It is invalid to send zero length packets for bulk
    if (direction == STORAGE_OPERATION_WRITE && dataLength == 0) {
        ERROR("__ExecuteCommand: cannot write data of length 0 to MSD devices.");
        return OS_EINVALPARAMS;
    }

    // Send the command, as there is no buffer provided here, we don't have to
    // worry about incompatible buffers.
    oserr = device->Operations->SendCommand(
            device,
            scsiCommand,
            sectorStart,
            dataLength,
            &transferCode
    );
    // The transport has logged the failure
    if (oserr != OS_EOK || transferCode != USBTRANSFERCODE_SUCCESS) {
        TRACE("__ExecuteCommand: failed to send the CBW command, transfer-code %u/%u", oserr, transferCode);
        *transferCodeOut = transferCode;
        return __TransportBlockResult(oserr);
    }

    // Do the data stage (shared for all protocol)
    while (bytesLeft != 0) {
        size_t bytesTransferred = 0;
        if (direction == STORAGE_OPERATION_READ) {
            oserr = device->Operations->ReadData(
                    device,
                    bufferHandle,
                    bufferOffset,
                    bytesLeft,
                    &transferCode,
                    &bytesTransferred
            );
        } else if (direction == STORAGE_OPERATION_WRITE) {
            oserr = device->Operations->WriteData(
                    device,
                    bufferHandle,
                    bufferOffset,
                    bytesLeft,
                    &transferCode,
                    &bytesTransferred
            );
        }
        if (oserr != OS_EOK) {
            return oserr;
        }
        TRACE("__ExecuteCommand: bytes-transferred: 0x%llx", bytesTransferred);

        // The transport has logged the failure
        if (transferCode != USBTRANSFERCODE_SUCCESS && transferCode != USBTRANSFERCODE_STALL) {
            TRACE("__ExecuteCommand: failed to transfer data, skipping status stage");
            *transferCodeOut = transferCode;
            return OS_EOK;
        }

        // A bulk-only device stalls the data stage when it ends the command
        // early, for example to report CHECK CONDITION. The data is not sent
        // again, so the status block is read next.
        if (transferCode == USBTRANSFERCODE_STALL && device->Protocol == ProtocolBulk) {
            return __GetStatusAfterStall(device, scsiCommand, transferCodeOut);
        }

        if (transferCode == USBTRANSFERCODE_STALL) {
            RetryCount--;
            if (RetryCount == 0) {
                ERROR("__ExecuteCommand: failed to transfer data, skipping status stage");
                *transferCodeOut = transferCode;
                return OS_EOK;
            }
            continue;
        }

        // A bulk-only device may send less data than the command block asked
        // for (a short packet). That ends its data stage, and the status
        // block comes next, with the missing bytes as its residue. Asking
        // for the rest would read the status block as data, and then wait
        // for a status block that never comes (bulk-only transport 6.7.2).
        if (device->Protocol == ProtocolBulk) {
            TRACE("__ExecuteCommand: data stage moved %" PRIuIN " of %" PRIuIN " bytes",
                  bytesTransferred, bytesLeft);
            break;
        }

        bytesLeft -= bytesTransferred;
        bufferOffset += bytesTransferred;
    }
    return __TransportBlockResult(device->Operations->GetStatus(device, transferCodeOut));
}

// Sends REQUEST SENSE and copies the sense data into senseOut. After a
// failed command this must be the next command, because the device keeps
// the sense data of the failure only until the next command arrives. Every
// failure is logged once before this returns.
static oserr_t
__ReadSense(
        _In_  MSDDevice_t* device,
        _Out_ ScsiSense_t* senseOut)
{
    ScsiSense_t*         senseBlock = NULL;
    enum USBTransferCode transferCode;
    oserr_t              oserr;

    oserr = BufferPoolAllocate(
            UsbRetrievePool(),
            sizeof(ScsiSense_t),
            (void**)&senseBlock
    );
    if (oserr != OS_EOK) {
        ERROR("MSD device %u: REQUEST SENSE: failed to allocate the sense buffer: %u",
              device->Descriptor.DeviceID, oserr);
        return oserr;
    }

    // A device may send less sense data than asked for. The bytes it does
    // not send then read as zero instead of old pool contents.
    memset(senseBlock, 0, sizeof(ScsiSense_t));

    oserr = __ExecuteCommand(
            device,
            STORAGE_OPERATION_READ,
            SCSI_REQUEST_SENSE,
            0,
            BufferPoolHandle(UsbRetrievePool()),
            BufferPoolOffset(UsbRetrievePool(), senseBlock),
            sizeof(ScsiSense_t),
            &transferCode
    );
    // __ExecuteCommand has logged every failure except a sense command that
    // the device itself failed.
    if (oserr != OS_EOK) {
        TRACE("__ReadSense: failed to send the sense command: %u", oserr);
    } else if (transferCode != USBTRANSFERCODE_SUCCESS) {
        if (__CommandFailedInStatus(device)) {
            ERROR("MSD device %u: REQUEST SENSE failed in its status block, the reason of the failure is unknown",
                  device->Descriptor.DeviceID);
        }
        oserr = OS_EDEVFAULT;
    } else {
        memcpy(senseOut, senseBlock, sizeof(ScsiSense_t));
    }

    __FreeCommandBuffer(device, SCSI_REQUEST_SENSE, senseBlock, oserr);
    return oserr;
}

// Reads the sense key and the additional sense code and qualifier. They sit
// at different bytes in the fixed and the descriptor format. Descriptor
// format holds the sense key in byte 1 and the code and qualifier in bytes 2
// and 3.
static oserr_t
__DecodeSense(
        _In_  const ScsiSense_t* sense,
        _Out_ uint8_t*           keyOut,
        _Out_ uint8_t*           codeOut,
        _Out_ uint8_t*           qualifierOut)
{
    const uint8_t* bytes = (const uint8_t*)sense;
    int            responseCode = SCSI_SENSE_RESPONSECODE(sense->ResponseStatus);

    if (responseCode == __SENSE_FIXED_CURRENT || responseCode == __SENSE_FIXED_DEFERRED) {
        *keyOut = SCSI_SENSE_KEY(sense->Flags);
        *codeOut = sense->AdditionalSenseCode;
        *qualifierOut = sense->AdditionalSenseQualifier;
        return OS_EOK;
    }
    if (responseCode == __SENSE_DESCRIPTOR_CURRENT || responseCode == __SENSE_DESCRIPTOR_DEFERRED) {
        *keyOut = bytes[1] & 0xF;
        *codeOut = bytes[2];
        *qualifierOut = bytes[3];
        return OS_EOK;
    }
    return OS_EPROTOCOL;
}

// Reads why the last command failed, after the device failed it in a valid
// status block. Sends REQUEST SENSE and decodes the sense key, the
// additional sense code and its qualifier. Every failure is logged once
// before this returns.
static oserr_t
__ReadFailureSense(
        _In_  MSDDevice_t* device,
        _In_  uint8_t      scsiCommand,
        _Out_ uint8_t*     keyOut,
        _Out_ uint8_t*     codeOut,
        _Out_ uint8_t*     qualifierOut)
{
    ScsiSense_t sense;
    oserr_t     oserr;

    oserr = __ReadSense(device, &sense);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __DecodeSense(&sense, keyOut, codeOut, qualifierOut);
    if (oserr != OS_EOK) {
        ERROR("MSD device %u: %s failed, and its sense data has the unknown response code 0x%x",
              device->Descriptor.DeviceID, MSDCommandName(scsiCommand),
              SCSI_SENSE_RESPONSECODE(sense.ResponseStatus));
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

// Sends one command during the device start, and sends it again while the
// sense data says that a new try can succeed. The device answers a failed
// command with sense data, which decides what happens next:
//  - UNIT ATTENTION (key 0x6): the unit was reset, or its medium may have
//    changed. The command is sent again at once.
//  - NOT READY, becoming ready (key 0x2, code 0x04, qualifier 0x01): the
//    command is sent again after __START_RETRY_DELAY_MS.
//  - NOT READY, medium not present (key 0x2, code 0x3A): the drive has no
//    medium. Nothing is logged, the caller decides.
//  - Anything else is a failure, and one error line names the sense key,
//    the code and the qualifier.
// Nothing is logged for a try that is followed by another try.
//
// Returns OS_EOK when the command passed, OS_ENOENT when the drive has no
// medium, OS_ETIMEOUT when the command did not pass in __START_TRIES tries,
// and another error for any other failure. Every result except OS_EOK and
// OS_ENOENT has been logged once.
static oserr_t
__SendStartCommand(
        _In_ MSDDevice_t* device,
        _In_ uint8_t      scsiCommand,
        _In_ uuid_t       bufferHandle,
        _In_ size_t       bufferOffset,
        _In_ size_t       dataLength)
{
    enum USBTransferCode transferCode;
    uint8_t              senseKey = 0;
    uint8_t              senseCode = 0;
    uint8_t              senseQualifier = 0;
    oserr_t              oserr;
    int                  tries;

    for (tries = 0; tries < __START_TRIES; tries++) {
        oserr = __ExecuteCommand(
                device,
                STORAGE_OPERATION_READ,
                scsiCommand,
                0,
                bufferHandle,
                bufferOffset,
                dataLength,
                &transferCode
        );
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (transferCode == USBTRANSFERCODE_SUCCESS) {
            return OS_EOK;
        }

        // Only a command that the device failed in a valid status block has
        // sense data. __ExecuteCommand has logged every other failure.
        if (!__CommandFailedInStatus(device)) {
            return OS_EDEVFAULT;
        }

        oserr = __ReadFailureSense(device, scsiCommand, &senseKey, &senseCode, &senseQualifier);
        if (oserr != OS_EOK) {
            return oserr;
        }
        TRACE("__SendStartCommand: command 0x%x failed, sense key 0x%x, code 0x%x/0x%x",
              scsiCommand, senseKey, senseCode, senseQualifier);

        if (senseKey == __SENSE_KEY_UNIT_ATTENTION) {
            continue;
        }

        if (senseKey == __SENSE_KEY_NOT_READY && senseCode == __SENSE_CODE_MEDIUM_NOT_PRESENT) {
            return OS_ENOENT;
        }

        if (senseKey == __SENSE_KEY_NOT_READY &&
            senseCode == __SENSE_CODE_NOT_READY &&
            senseQualifier == __SENSE_QUALIFIER_BECOMING_READY) {
            if (thrd_sleep(&(struct timespec) { .tv_nsec = __START_RETRY_DELAY_MS * NSEC_PER_MSEC }, NULL)
                    != thrd_success) {
                ERROR("MSD device %u: failed to wait for the unit to become ready",
                      device->Descriptor.DeviceID);
                return OS_EUNKNOWN;
            }
            continue;
        }

        ERROR("MSD device %u: %s failed: %s (sense key 0x%x, code 0x%x/0x%x)",
              device->Descriptor.DeviceID, MSDCommandName(scsiCommand), g_senseKeys[senseKey],
              senseKey, senseCode, senseQualifier);
        return OS_EDEVFAULT;
    }

    ERROR("MSD device %u: %s did not pass in %i tries (last sense key 0x%x, code 0x%x/0x%x)",
          device->Descriptor.DeviceID, MSDCommandName(scsiCommand), __START_TRIES,
          senseKey, senseCode, senseQualifier);
    return OS_ETIMEOUT;
}

// The UFI command set of the CB and CBI transports has no status stage that
// reports a failed command, so floppy drives are not asked with TEST UNIT
// READY. They are asked for sense data instead, and sense data with a valid
// response code means the drive answers. Nothing is logged for a try that
// is followed by another try.
static oserr_t
__WaitReadyUfi(
        _In_ MSDDevice_t* device)
{
    ScsiSense_t sense;
    int         responseCode = 0;
    oserr_t     oserr;
    int         tries;

    for (tries = 0; tries < __UFI_READY_TRIES; tries++) {
        oserr = __ReadSense(device, &sense);
        if (oserr != OS_EOK) {
            return oserr;
        }

        // Must be either 0x70, 0x71, 0x72, 0x73
        responseCode = SCSI_SENSE_RESPONSECODE(sense.ResponseStatus);
        if (responseCode >= __SENSE_FIXED_CURRENT && responseCode <= __SENSE_DESCRIPTOR_DEFERRED) {
            TRACE("Sense Status: %s", g_senseKeys[SCSI_SENSE_KEY(sense.Flags)]);
            return OS_EOK;
        }

        if (thrd_sleep(&(struct timespec) { .tv_nsec = __START_RETRY_DELAY_MS * NSEC_PER_MSEC }, NULL)
                != thrd_success) {
            ERROR("MSD device %u: failed to wait for the drive to answer", device->Descriptor.DeviceID);
            return OS_EUNKNOWN;
        }
    }

    ERROR("MSD device %u: invalid sense response code 0x%x after %i tries",
          device->Descriptor.DeviceID, responseCode, __UFI_READY_TRIES);
    return OS_ETIMEOUT;
}

// Reads the number of sectors and the sector size. READ CAPACITY (10)
// answers 0xFFFFFFFF as the last sector when the disk has more sectors than
// it can describe, and READ CAPACITY (16) is sent then. Results are those of
// __SendStartCommand. A sector size of 0 is a fault of the device, as no
// transfer could be sized with it, and fails with OS_EDEVFAULT.
static oserr_t
__ReadCapabilities(
        _In_ MSDDevice_t* device)
{
    StorageDescriptor_t* descriptor = &device->Descriptor;
    uint32_t*            capabilitesPointer = NULL;
    oserr_t              oserr;

    oserr = BufferPoolAllocate(
            UsbRetrievePool(),
            sizeof(ScsiExtendedCaps_t),
            (void**)&capabilitesPointer
    );
    if (oserr != OS_EOK) {
        ERROR("MSD device %u: READ CAPACITY: failed to allocate the capacity buffer: %u",
              device->Descriptor.DeviceID, oserr);
        return oserr;
    }

    // Bytes the device does not send read as zero.
    memset(capabilitesPointer, 0, sizeof(ScsiExtendedCaps_t));

    oserr = __SendStartCommand(
            device,
            SCSI_READ_CAPACITY,
            BufferPoolHandle(UsbRetrievePool()),
            BufferPoolOffset(UsbRetrievePool(), capabilitesPointer),
            8
    );
    if (oserr == OS_EOK && capabilitesPointer[0] == 0xFFFFFFFF) {
        ScsiExtendedCaps_t* extendedCaps = (ScsiExtendedCaps_t*)capabilitesPointer;

        // Perform extended-caps read command
        oserr = __SendStartCommand(
                device,
                SCSI_READ_CAPACITY_16,
                BufferPoolHandle(UsbRetrievePool()),
                BufferPoolOffset(UsbRetrievePool(), capabilitesPointer),
                sizeof(ScsiExtendedCaps_t)
        );
        if (oserr == OS_EOK) {
            // Capabilities are returned in reverse byte-order
            descriptor->SectorCount = rev64(extendedCaps->SectorCount) + 1;
            descriptor->SectorSize = rev32(extendedCaps->SectorSize);
            device->IsExtended = 1;
        }
    } else if (oserr == OS_EOK) {
        // Capabilities are returned in reverse byte-order
        descriptor->SectorCount = (uint64_t)rev32(capabilitesPointer[0]) + 1;
        descriptor->SectorSize = rev32(capabilitesPointer[1]);
    }
    TRACE("__ReadCapabilities: result %u, sectorCount=%llu, sectorSize=%u",
          oserr, descriptor->SectorCount, descriptor->SectorSize);

    if (oserr == OS_EOK && descriptor->SectorSize == 0) {
        ERROR("MSD device %u: READ CAPACITY gave a sector size of 0", device->Descriptor.DeviceID);
        oserr = OS_EDEVFAULT;
    }

    __FreeCommandBuffer(device, SCSI_READ_CAPACITY, capabilitesPointer, oserr);
    return oserr;
}

// Copies a text field of the INQUIRY data (vendor or product) into a C
// string. The field is padded with spaces, which are left out. Bytes that are
// not printable ASCII are shown as '?'. textOut must hold length + 1 bytes.
static void
__CopyInquiryText(
        _Out_ char*          textOut,
        _In_  const uint8_t* field,
        _In_  size_t         length)
{
    size_t i;

    for (i = 0; i < length; i++) {
        textOut[i] = (field[i] >= 0x20 && field[i] < 0x7F) ? (char)field[i] : '?';
    }
    while (length > 0 && (textOut[length - 1] == ' ' || field[length - 1] == 0)) {
        length--;
    }
    textOut[length] = '\0';
}

// Brings the unit up in the order the devices expect: INQUIRY first, then
// TEST UNIT READY until the unit is ready, then READ CAPACITY. The vendor and
// product text of the INQUIRY data are copied to vendorOut (9 bytes) and
// productOut (17 bytes). Results are those of __SendStartCommand.
static oserr_t
__StartUnit(
        _In_  MSDDevice_t* device,
        _Out_ char*        vendorOut,
        _Out_ char*        productOut)
{
    ScsiInquiry_t* inquiryData = NULL;
    oserr_t        oserr;

    oserr = BufferPoolAllocate(
            UsbRetrievePool(),
            sizeof(ScsiInquiry_t),
            (void**)&inquiryData
    );
    if (oserr != OS_EOK) {
        ERROR("MSD device %u: INQUIRY: failed to allocate the inquiry buffer: %u",
              device->Descriptor.DeviceID, oserr);
        return oserr;
    }

    // Bytes the device does not send read as zero, which ends the texts.
    memset(inquiryData, 0, sizeof(ScsiInquiry_t));
    oserr = __SendStartCommand(
            device,
            SCSI_INQUIRY,
            BufferPoolHandle(UsbRetrievePool()),
            BufferPoolOffset(UsbRetrievePool(), inquiryData),
            sizeof(ScsiInquiry_t)
    );
    if (oserr == OS_EOK) {
        __CopyInquiryText(vendorOut, inquiryData->VendorIdentification,
                          sizeof(inquiryData->VendorIdentification));
        __CopyInquiryText(productOut, inquiryData->ProductIdentification,
                          sizeof(inquiryData->ProductIdentification));
    }
    __FreeCommandBuffer(device, SCSI_INQUIRY, inquiryData, oserr);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (device->Protocol == ProtocolBulk) {
        oserr = __SendStartCommand(device, SCSI_TEST_UNIT_READY, 0, 0, 0);
    } else {
        oserr = __WaitReadyUfi(device);
    }
    if (oserr != OS_EOK) {
        return oserr;
    }

    device->IsReady = 1;
    return __ReadCapabilities(device);
}

oserr_t
MSDDeviceStart(
        _In_ MSDDevice_t* device)
{
    char    vendor[sizeof(((ScsiInquiry_t*)0)->VendorIdentification) + 1] = { 0 };
    char    product[sizeof(((ScsiInquiry_t*)0)->ProductIdentification) + 1] = { 0 };
    oserr_t oserr;

    // Every bulk transfer of the start gets a time limit, so a transfer that
    // the controller never finishes ends the start with one error line. The
    // limit is removed again for the reads and writes that follow.
    device->TransferTimeoutMs = MSD_START_TRANSFER_TIMEOUT_MS;
    oserr = __StartUnit(device, vendor, product);
    device->TransferTimeoutMs = 0;

    if (oserr == OS_ENOENT) {
        DEBUG("MSD device %u: no medium, the drive is not used (a medium inserted later is not detected)",
              device->Descriptor.DeviceID);
    } else if (oserr == OS_EOK) {
        DEBUG("MSD device %u: %s %s, %llu sectors of %u bytes",
              device->Descriptor.DeviceID, vendor, product,
              (unsigned long long)device->Descriptor.SectorCount, (unsigned int)device->Descriptor.SectorSize);
    }
    return oserr;
}

static void
__SelectScsiTransferCommand(
        _In_  MSDDevice_t* device,
        _In_  int          direction,
        _Out_ uint8_t*     commandOut,
        _Out_ size_t*      maxSectorsCountOut)
{
    // Detect limits based on type of device and protocol
    if (device->Protocol == ProtocolCB || device->Protocol == ProtocolCBI) {
        *commandOut         = (direction == STORAGE_OPERATION_READ) ? SCSI_READ_6 : SCSI_WRITE_6;
        *maxSectorsCountOut = UINT8_MAX;
    } else if (!device->IsExtended) {
        *commandOut         = (direction == STORAGE_OPERATION_READ) ? SCSI_READ : SCSI_WRITE;
        *maxSectorsCountOut = UINT16_MAX;
    } else {
        *commandOut         = (direction == STORAGE_OPERATION_READ) ? SCSI_READ_16 : SCSI_WRITE_16;
        *maxSectorsCountOut = UINT32_MAX;
    }
}

// Logs one line for a read or write that the device failed in its status
// block, with the sense key, code and qualifier. __ReadFailureSense logs its
// own failure, so nothing more is logged then.
static void
__LogFailedTransfer(
        _In_ MSDDevice_t* device,
        _In_ uint8_t      scsiCommand)
{
    uint8_t senseKey;
    uint8_t senseCode;
    uint8_t senseQualifier;
    oserr_t oserr;

    oserr = __ReadFailureSense(device, scsiCommand, &senseKey, &senseCode, &senseQualifier);
    if (oserr != OS_EOK) {
        return;
    }

    ERROR("MSD device %u: %s failed: %s (sense key 0x%x, code 0x%x/0x%x)",
          device->Descriptor.DeviceID, MSDCommandName(scsiCommand), g_senseKeys[senseKey],
          senseKey, senseCode, senseQualifier);
}

static oserr_t
__TransferSectors(
        _In_  MSDDevice_t* device,
        _In_  int          direction,
        _In_  uint64_t     sector,
        _In_  uuid_t       bufferHandle,
        _In_  unsigned int bufferOffset,
        _In_  size_t       sectorCount,
        _Out_ size_t*      sectorsTransferred)
{
    enum USBTransferCode transferCode;
    oserr_t              oserr;
    size_t               sectorsToBeTransferred;
    uint8_t              command;
    size_t               maxSectorsPerCommand;

    TRACE("__TransferSectors(direction=%u, sector=%llu, count=%" PRIuIN ")",
        direction, sector, sectorCount);

    // Protect against bad start sector
    if (sector >= device->Descriptor.SectorCount) {
        return OS_EINVALPARAMS;
    }

    // Of course it's possible that the requester is requesting too much data in one
    // go, so we will have to clamp some of the values. Is the sector valid first of all?
    TRACE("__TransferSectors: max sector available: %" PRIuIN, device->Descriptor.SectorCount);
    sectorsToBeTransferred = sectorCount;
    if ((sector + sectorsToBeTransferred) >= device->Descriptor.SectorCount) {
        sectorsToBeTransferred = device->Descriptor.SectorCount - sector;
    }
    
    // Detect limits based on type of device and protocol
    __SelectScsiTransferCommand(device, direction, &command, &maxSectorsPerCommand);
    sectorsToBeTransferred = MIN(sectorsToBeTransferred, maxSectorsPerCommand);

    // protect against zero reads
    if (sectorsToBeTransferred == 0) {
        return OS_EINVALPARAMS;
    }

    TRACE("__TransferSectors: command %u, max sectors for command %u", command, maxSectorsPerCommand);
    oserr = __ExecuteCommand(
            device,
            direction,
            command,
            sector,
            bufferHandle,
            bufferOffset,
            sectorsToBeTransferred * device->Descriptor.SectorSize,
            &transferCode
    );
    if (oserr != OS_EOK || transferCode != USBTRANSFERCODE_SUCCESS) {
        // __ExecuteCommand has logged every failure except a command that
        // the device failed in its status block. The sense data tells why,
        // and reading it is logged once.
        if (oserr == OS_EOK && __CommandFailedInStatus(device)) {
            __LogFailedTransfer(device, command);
        }
        if (sectorsTransferred) {
            *sectorsTransferred = 0;
        }
        return oserr;
    } else if (sectorsTransferred) {
        *sectorsTransferred = sectorsToBeTransferred;
        if (device->StatusBlock->DataResidue) {
            // Data residue is in bytes not transferred as it does not seem
            // required that we transfer in sectors
            size_t SectorsLeft = DIVUP(device->StatusBlock->DataResidue, 
                device->Descriptor.SectorSize);
            *sectorsTransferred -= SectorsLeft;
        }
    }
    return OS_EOK;
}

void
ctt_storage_transfer_invocation(
    _In_ struct gracht_message*         message,
    _In_ uuid_t                         deviceId,
    _In_ enum sys_transfer_direction    direction,
    _In_ unsigned int                   sectorLow,
    _In_ unsigned int                   sectorHigh,
    _In_ const struct sys_shm_transfer* buffer,
    _In_ size_t                         sectorCount)
{
    OSHandle_t   attachment = { 0 };
    size_t       offset;
    MSDDevice_t* device = MsdDeviceGet(deviceId);
    oserr_t      status;
    UInteger64_t sector;
    size_t       sectorsTransferred = 0;
    
    sector.u.LowPart = sectorLow;
    sector.u.HighPart = sectorHigh;
    
    if (direction != SYS_TRANSFER_DIRECTION_READ &&
        direction != SYS_TRANSFER_DIRECTION_WRITE) {
        ctt_storage_transfer_response(message, OS_EINVALPARAMS, 0);
        return;
    }
    if (device == NULL) {
        ctt_storage_transfer_response(message, OS_ENOENT, 0);
        return;
    }

    status = StorageAttachTransfer(
        buffer,
        device->Descriptor.SectorSize,
        sectorCount,
        direction == SYS_TRANSFER_DIRECTION_WRITE,
        &attachment,
        &offset
    );
    if (status != OS_EOK) {
        ctt_storage_transfer_response(message, status, 0);
        return;
    }

    // Protocol directions (0/1) differ from internal storage operations (1/2).
    status = __TransferSectors(
        device,
        direction == SYS_TRANSFER_DIRECTION_READ ?
            STORAGE_OPERATION_READ : STORAGE_OPERATION_WRITE,
        sector.QuadPart,
        attachment.ID,
        offset,
        sectorCount,
        &sectorsTransferred
    );
    OSHandleDestroy(&attachment);
    ctt_storage_transfer_response(message, status, sectorsTransferred);
}

// Sends SYNCHRONIZE CACHE (10) for the whole medium, without a data phase.
// A disk that answers ILLEGAL REQUEST does not implement the command, which
// is common for USB sticks. It offers no way to flush its cache, so the
// flush is treated as done and the disk is marked so later flushes skip the
// command. This is logged once per disk. Every other failure fails the flush.
static oserr_t
__SynchronizeCache(
        _In_ MSDDevice_t* device)
{
    enum USBTransferCode transferCode;
    ScsiSense_t          sense;
    uint8_t              senseKey;
    uint8_t              senseCode;
    uint8_t              senseQualifier;
    oserr_t              oserr;

    // When the command block itself fails, no new status block arrives. The
    // status block of an earlier failed command must not be read as the
    // status of this one, so it is cleared first.
    memset(device->StatusBlock, 0, sizeof(MsdCommandStatus_t));

    oserr = __ExecuteCommand(
            device,
            STORAGE_OPERATION_READ,
            SCSI_SYNC_CACHE,
            0,
            0,
            0,
            0,
            &transferCode
    );
    if (oserr != OS_EOK) {
        ERROR("__SynchronizeCache: failed to send the command: %u", oserr);
        return oserr;
    }
    if (transferCode == USBTRANSFERCODE_SUCCESS) {
        return OS_EOK;
    }

    if (!__CommandFailedInStatus(device)) {
        ERROR("__SynchronizeCache: command failed, transfer-code %u", transferCode);
        return OS_EDEVFAULT;
    }

    oserr = __ReadSense(device, &sense);
    if (oserr != OS_EOK) {
        ERROR("__SynchronizeCache: failed to read why the command failed: %u", oserr);
        return OS_EDEVFAULT;
    }

    oserr = __DecodeSense(&sense, &senseKey, &senseCode, &senseQualifier);
    if (oserr != OS_EOK) {
        ERROR("__SynchronizeCache: unknown sense response code 0x%x",
              SCSI_SENSE_RESPONSECODE(sense.ResponseStatus));
        return OS_EDEVFAULT;
    }

    if (senseKey == __SENSE_KEY_ILLEGAL_REQUEST) {
        WARNING("MSD device %u does not take SYNCHRONIZE CACHE (sense code 0x%x/0x%x), "
                "flushes are answered without it",
                device->Descriptor.DeviceID, senseCode, senseQualifier);
        device->SyncCache = MsdSyncCacheRejected;
        return OS_EOK;
    }

    ERROR("__SynchronizeCache: %s (sense code 0x%x/0x%x)",
          g_senseKeys[senseKey], senseCode, senseQualifier);
    return OS_EDEVFAULT;
}

void
ctt_storage_flush_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    MSDDevice_t* device = MsdDeviceGet(deviceId);
    oserr_t      status;

    if (device == NULL) {
        ctt_storage_flush_response(message, OS_ENOENT);
        return;
    }

    // The UFI command set of the CB and CBI transports (floppy drives) has
    // no SYNCHRONIZE CACHE, so there is no command to send.
    if (device->Protocol != ProtocolBulk || device->SyncCache == MsdSyncCacheRejected) {
        ctt_storage_flush_response(message, OS_EOK);
        return;
    }

    status = __SynchronizeCache(device);
    ctt_storage_flush_response(message, status);
}
