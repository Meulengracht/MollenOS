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
 *  - Bulk Protocol Implementation
 */

//#define __TRACE

#define BULK_RESET      0x1
#define BULK_RESET_IN   0x2
#define BULK_RESET_OUT  0x4
#define BULK_RESET_ALL  (BULK_RESET | BULK_RESET_IN | BULK_RESET_OUT)

#include <usb/usb.h>
#include <os/syslog.h>
#include <stdio.h>
#include <string.h>
#include "../msd.h"

// The bulk-only reset is sent again while the device answers it with NAK,
// at most this many times. Each try has the time limit of UsbExecutePacket.
#define __BULK_RESET_TRIES 3

// Names the request of a reset recovery that failed, so the stage that
// needed the recovery can name it in its one error line.
struct __RecoveryFailure {
    // The failed request, for example "CLEAR_FEATURE(ENDPOINT_HALT) on bulk-in".
    const char*  Request;
    // The transfer code of a control request, or the OS error of a reset of
    // the controller's endpoint.
    unsigned int Code;
};

// Sends the bulk-only reset request. OS_ECANCELLED means that the device is gone: a
// detach cancels the request, or the disk is being removed.
static oserr_t
__ResetBulk(
        _In_  MSDDevice_t*              device,
        _Out_ struct __RecoveryFailure* failureOut)
{
    enum USBTransferCode code  = USBTRANSFERCODE_NAK;
    int                  tries = 0;

    // Reset is 
    // 0x21 | 0xFF | wIndex - Interface
    while (code == USBTRANSFERCODE_NAK && tries < __BULK_RESET_TRIES) {
        if (MsdDeviceIsGone(device)) {
            return OS_ECANCELLED;
        }
        code = UsbExecutePacket(
                &device->Device->DeviceContext,
                USBPACKET_DIRECTION_CLASS | USBPACKET_DIRECTION_INTERFACE,
                MSD_REQUEST_RESET,
                0, 0,
                (uint16_t)device->InterfaceId,
                0,
                NULL
        );
        tries++;
    }

    TRACE("__ResetBulk: done after %i iterations", tries);
    if (code == USBTRANSFERCODE_CANCELLED || MsdDeviceIsGone(device)) {
        return OS_ECANCELLED;
    }
    if (code != USBTRANSFERCODE_SUCCESS) {
        failureOut->Request = "the bulk-only reset request";
        failureOut->Code = code;
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Clears the halt of a bulk endpoint on the device (CLEAR_FEATURE), which
// also sets the device's data toggle back to DATA0, then resets the
// controller's side of the endpoint the same way. OS_ECANCELLED means that the device
// is gone. The controller driver does not know the device (OS_ENOENT) after a detach.
static oserr_t
__ClearAndResetEndpoint(
        _In_  MSDDevice_t*               device,
        _In_  usb_endpoint_descriptor_t* endpoint,
        _Out_ struct __RecoveryFailure*  failureOut)
{
    bool                 in = (endpoint->Address & USB_ENDPOINT_ADDRESS_IN) != 0;
    enum USBTransferCode status;
    oserr_t              oserr;

    if (MsdDeviceIsGone(device)) {
        return OS_ECANCELLED;
    }

    status = UsbClearFeature(
            &device->Device->DeviceContext,
            USBPACKET_DIRECTION_ENDPOINT,
            USB_ENDPOINT_ADDRESS(endpoint->Address),
            USB_FEATURE_HALT
    );
    if (status == USBTRANSFERCODE_CANCELLED || MsdDeviceIsGone(device)) {
        return OS_ECANCELLED;
    }
    if (status != USBTRANSFERCODE_SUCCESS) {
        failureOut->Request = in ? "CLEAR_FEATURE(ENDPOINT_HALT) on bulk-in" :
                                   "CLEAR_FEATURE(ENDPOINT_HALT) on bulk-out";
        failureOut->Code = status;
        return OS_EUNKNOWN;
    }
    
    // The direction bit stays in the address, so a controller can tell bulk
    // IN 0x81 from bulk OUT 0x01.
    oserr = UsbEndpointReset(
        &device->Device->DeviceContext,
        (uint8_t)(endpoint->Address & (USB_ENDPOINT_ADDRESS_IN | 0x0F))
    );
    if (oserr == OS_ENOENT || MsdDeviceIsGone(device)) {
        return OS_ECANCELLED;
    }
    if (oserr != OS_EOK) {
        failureOut->Request = in ? "the controller's reset of bulk-in" : "the controller's reset of bulk-out";
        failureOut->Code = oserr;
    }
    return oserr;
}

// Runs the parts of the bulk-only reset recovery that resetType selects.
// Nothing is logged here: on failure, failureOut names the request that
// failed, and the caller logs it with the stage that needed the recovery.
// OS_ECANCELLED means that the device is gone. failureOut is not set then, and the
// caller logs nothing.
static oserr_t
__ResetRecovery(
        _In_  MSDDevice_t*              device,
        _In_  int                       resetType,
        _Out_ struct __RecoveryFailure* failureOut)
{
    oserr_t oserr = OS_EOK;
    TRACE("__ResetRecovery(type=%i)", resetType);

    // Perform an initial reset
    if (resetType & BULK_RESET) {
        oserr = __ResetBulk(device, failureOut);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    // Clear HALT/STALL features on both in and out endpoints
    if (resetType & BULK_RESET_IN) {
        oserr = __ClearAndResetEndpoint(device, device->In, failureOut);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    
    if (resetType & BULK_RESET_OUT) {
        oserr = __ClearAndResetEndpoint(device, device->Out, failureOut);
    }
    return oserr;
}

// Logs the one error line of a stage of a command that failed. The line
// names the device, the command, the stage ("command stage", "data stage" or
// "status stage") and the result of the transfer, and the request of the
// reset recovery that failed afterwards, if any (recoveryFailure may be NULL).
// Nothing is logged for OS_ECANCELLED or for a disk that is gone.
static void
__LogStageFailure(
    _In_ MSDDevice_t*                    device,
    _In_ const char*                     stage,
    _In_ oserr_t                         oserr,
    _In_ enum USBTransferCode            transferCode,
    _In_ const struct __RecoveryFailure* recoveryFailure)
{
    const char* command = device->CommandBlock != NULL ?
            MSDCommandName(device->CommandBlock->CommandBytes[0]) : "command";
    char        result[256];

    if (oserr == OS_ECANCELLED || MsdDeviceIsGone(device)) {
        TRACE("MSD device %u: %s %s ended, the device is gone", device->Descriptor.DeviceID, command, stage);
        return;
    }

    MSDTransferDescribe(device, oserr, transferCode, &result[0], sizeof(result));
    if (recoveryFailure != NULL) {
        ERROR("MSD device %u: %s %s: %s, then %s failed (code %u)",
              device->Descriptor.DeviceID, command, stage, &result[0],
              recoveryFailure->Request, recoveryFailure->Code);
    } else {
        ERROR("MSD device %u: %s %s: %s", device->Descriptor.DeviceID, command, stage, &result[0]);
    }
}

// Runs the full reset recovery for a stage that failed, and logs the one error line of
// the stage. Returns oserr, the result of the stage. When the device turns out to be
// gone, OS_ECANCELLED is returned and nothing is logged.
static oserr_t
__RecoverStage(
    _In_ MSDDevice_t*         device,
    _In_ const char*          stage,
    _In_ oserr_t              oserr,
    _In_ enum USBTransferCode transferCode)
{
    struct __RecoveryFailure failure;
    oserr_t                  recovery;

    TRACE("__RecoverStage: performing a recovery-reset on the device");
    recovery = __ResetRecovery(device, BULK_RESET_ALL, &failure);
    if (recovery == OS_ECANCELLED) {
        return OS_ECANCELLED;
    }
    __LogStageFailure(device, stage, oserr, transferCode, recovery != OS_EOK ? &failure : NULL);
    return oserr;
}

static void
__ConstructSCSICommand(
    _In_ MsdCommandBlock_t* commandBlock,
    _In_ uint8_t            scsiCommand,
    _In_ uint64_t           sectorLba,
    _In_ uint32_t           dataLen,
    _In_ uint16_t           sectorSize)
{
    memset((void*)commandBlock, 0, sizeof(MsdCommandBlock_t));
    commandBlock->Signature = MSD_CBW_SIGNATURE;
    commandBlock->Tag       = MSD_TAG_SIGNATURE | scsiCommand;
    commandBlock->CommandBytes[0] = scsiCommand;
    commandBlock->DataLength = dataLen;

    // Switch between supported/implemented commands
    switch (scsiCommand) {
        // Test Unit Ready - 6 (OUT)
        case SCSI_TEST_UNIT_READY: {
            commandBlock->Flags  = MSD_CBW_OUT;
            commandBlock->Length = 6;
        } break;

        // Request Sense - 6 (IN)
        case SCSI_REQUEST_SENSE: {
            commandBlock->Flags  = MSD_CBW_IN;
            commandBlock->Length = 6;
            commandBlock->CommandBytes[4] = 18; // Response length
        } break;

        // Inquiry - 6 (IN)
        case SCSI_INQUIRY: {
            commandBlock->Flags  = MSD_CBW_IN;
            commandBlock->Length = 6;
            commandBlock->CommandBytes[4] = 36; // Response length
        } break;

        // Synchronize Cache - 10 (no data). The LBA and the block count stay
        // zero, which asks for the whole medium. IMMED stays clear, so the
        // status arrives only after the cache is written.
        case SCSI_SYNC_CACHE: {
            commandBlock->Flags  = MSD_CBW_OUT;
            commandBlock->Length = 10;
        } break;

        // Read Capacities - 10 (IN)
        case SCSI_READ_CAPACITY: {
            commandBlock->Flags  = MSD_CBW_IN;
            commandBlock->Length = 10;

            // LBA
            commandBlock->CommandBytes[2] = ((sectorLba >> 24) & 0xFF);
            commandBlock->CommandBytes[3] = ((sectorLba >> 16) & 0xFF);
            commandBlock->CommandBytes[4] = ((sectorLba >> 8) & 0xFF);
            commandBlock->CommandBytes[5] = (sectorLba & 0xFF);
        } break;

        // Read Capacities - 16 (IN)
        case SCSI_READ_CAPACITY_16: {
            commandBlock->Flags  = MSD_CBW_IN;
            commandBlock->Length = 16;
            commandBlock->CommandBytes[1] = 0x10; // Service Action

            // LBA
            commandBlock->CommandBytes[2] = ((sectorLba >> 56) & 0xFF);
            commandBlock->CommandBytes[3] = ((sectorLba >> 48) & 0xFF);
            commandBlock->CommandBytes[4] = ((sectorLba >> 40) & 0xFF);
            commandBlock->CommandBytes[5] = ((sectorLba >> 32) & 0xFF);
            commandBlock->CommandBytes[6] = ((sectorLba >> 24) & 0xFF);
            commandBlock->CommandBytes[7] = ((sectorLba >> 16) & 0xFF);
            commandBlock->CommandBytes[8] = ((sectorLba >> 8) & 0xFF);
            commandBlock->CommandBytes[9] = (sectorLba & 0xFF);

            // Sector Count
            commandBlock->CommandBytes[10] = ((dataLen >> 24) & 0xFF);
            commandBlock->CommandBytes[11] = ((dataLen >> 16) & 0xFF);
            commandBlock->CommandBytes[12] = ((dataLen >> 8) & 0xFF);
            commandBlock->CommandBytes[13] = (dataLen & 0xFF);
        } break;

        // Read - 6 (IN)
        case SCSI_READ_6: {
            uint8_t NumSectors = (uint8_t)(dataLen / sectorSize);
            if (dataLen % sectorSize) {
                NumSectors++;
            }
            commandBlock->Flags  = MSD_CBW_IN;
            commandBlock->Length = 6;

            // LBA
            commandBlock->CommandBytes[1] = ((sectorLba >> 16) & 0x1F);
            commandBlock->CommandBytes[2] = ((sectorLba >> 8) & 0xFF);
            commandBlock->CommandBytes[3] = (sectorLba & 0xFF);

            // Sector Count
            commandBlock->CommandBytes[4] = NumSectors;
        } break;

        // Read - 10 (IN)
        case SCSI_READ: {
            uint16_t NumSectors = (uint16_t)(dataLen / sectorSize);
            if (dataLen % sectorSize) {
                NumSectors++;
            }
            commandBlock->Flags  = MSD_CBW_IN;
            commandBlock->Length = 10;

            // LBA
            commandBlock->CommandBytes[2] = ((sectorLba >> 24) & 0xFF);
            commandBlock->CommandBytes[3] = ((sectorLba >> 16) & 0xFF);
            commandBlock->CommandBytes[4] = ((sectorLba >> 8) & 0xFF);
            commandBlock->CommandBytes[5] = (sectorLba & 0xFF);

            // Sector Count
            commandBlock->CommandBytes[7] = ((NumSectors >> 8) & 0xFF);
            commandBlock->CommandBytes[8] = (NumSectors & 0xFF);
        } break;

        // Read - 12 (IN)
        case SCSI_READ_12: {
            uint32_t NumSectors = (uint32_t)(dataLen / sectorSize);
            if (dataLen % sectorSize) {
                NumSectors++;
            }
            commandBlock->Flags  = MSD_CBW_IN;
            commandBlock->Length = 12;

            // LBA
            commandBlock->CommandBytes[2] = ((sectorLba >> 24) & 0xFF);
            commandBlock->CommandBytes[3] = ((sectorLba >> 16) & 0xFF);
            commandBlock->CommandBytes[4] = ((sectorLba >> 8) & 0xFF);
            commandBlock->CommandBytes[5] = (sectorLba & 0xFF);

            // Sector Count
            commandBlock->CommandBytes[6] = ((NumSectors >> 24) & 0xFF);
            commandBlock->CommandBytes[7] = ((NumSectors >> 16) & 0xFF);
            commandBlock->CommandBytes[8] = ((NumSectors >> 8) & 0xFF);
            commandBlock->CommandBytes[9] = (NumSectors & 0xFF);
        } break;

        // Read - 16 (IN)
        case SCSI_READ_16: {
            uint32_t NumSectors = (uint32_t)(dataLen / sectorSize);
            if (dataLen % sectorSize) {
                NumSectors++;
            }
            commandBlock->Flags  = MSD_CBW_IN;
            commandBlock->Length = 16;

            // LBA
            commandBlock->CommandBytes[2] = ((sectorLba >> 56) & 0xFF);
            commandBlock->CommandBytes[3] = ((sectorLba >> 48) & 0xFF);
            commandBlock->CommandBytes[4] = ((sectorLba >> 40) & 0xFF);
            commandBlock->CommandBytes[5] = ((sectorLba >> 32) & 0xFF);
            commandBlock->CommandBytes[6] = ((sectorLba >> 24) & 0xFF);
            commandBlock->CommandBytes[7] = ((sectorLba >> 16) & 0xFF);
            commandBlock->CommandBytes[8] = ((sectorLba >> 8) & 0xFF);
            commandBlock->CommandBytes[9] = (sectorLba & 0xFF);

            // Sector Count
            commandBlock->CommandBytes[10] = ((NumSectors >> 24) & 0xFF);
            commandBlock->CommandBytes[11] = ((NumSectors >> 16) & 0xFF);
            commandBlock->CommandBytes[12] = ((NumSectors >> 8) & 0xFF);
            commandBlock->CommandBytes[13] = (NumSectors & 0xFF);
        } break;

        // Write - 6 (OUT)
        case SCSI_WRITE_6: {
            uint8_t NumSectors = (uint8_t)(dataLen / sectorSize);
            if (dataLen % sectorSize) {
                NumSectors++;
            }
            commandBlock->Flags  = MSD_CBW_OUT;
            commandBlock->Length = 6;

            // LBA
            commandBlock->CommandBytes[1] = ((sectorLba >> 16) & 0x1F);
            commandBlock->CommandBytes[2] = ((sectorLba >> 8) & 0xFF);
            commandBlock->CommandBytes[3] = (sectorLba & 0xFF);

            // Sector Count
            commandBlock->CommandBytes[4] = NumSectors;
        } break;

        // Write - 10 (OUT)
        case SCSI_WRITE: {
            uint16_t NumSectors = (uint16_t)(dataLen / sectorSize);
            if (dataLen % sectorSize) {
                NumSectors++;
            }
            commandBlock->Flags  = MSD_CBW_OUT;
            commandBlock->Length = 10;

            // LBA
            commandBlock->CommandBytes[2] = ((sectorLba >> 24) & 0xFF);
            commandBlock->CommandBytes[3] = ((sectorLba >> 16) & 0xFF);
            commandBlock->CommandBytes[4] = ((sectorLba >> 8) & 0xFF);
            commandBlock->CommandBytes[5] = (sectorLba & 0xFF);

            // Sector Count
            commandBlock->CommandBytes[7] = ((NumSectors >> 8) & 0xFF);
            commandBlock->CommandBytes[8] = (NumSectors & 0xFF);
        } break;

        // Write - 12 (OUT)
        case SCSI_WRITE_12: {
            uint32_t NumSectors = (uint32_t)(dataLen / sectorSize);
            if (dataLen % sectorSize) {
                NumSectors++;
            }
            commandBlock->Flags  = MSD_CBW_OUT;
            commandBlock->Length = 12;

            // LBA
            commandBlock->CommandBytes[2] = ((sectorLba >> 24) & 0xFF);
            commandBlock->CommandBytes[3] = ((sectorLba >> 16) & 0xFF);
            commandBlock->CommandBytes[4] = ((sectorLba >> 8) & 0xFF);
            commandBlock->CommandBytes[5] = (sectorLba & 0xFF);

            // Sector Count
            commandBlock->CommandBytes[6] = ((NumSectors >> 24) & 0xFF);
            commandBlock->CommandBytes[7] = ((NumSectors >> 16) & 0xFF);
            commandBlock->CommandBytes[8] = ((NumSectors >> 8) & 0xFF);
            commandBlock->CommandBytes[9] = (NumSectors & 0xFF);
        } break;

        // Write - 16 (OUT)
        case SCSI_WRITE_16: {
            uint32_t NumSectors = (uint32_t)(dataLen / sectorSize);
            if (dataLen % sectorSize) {
                NumSectors++;
            }
            commandBlock->Flags  = MSD_CBW_OUT;
            commandBlock->Length = 16;

            // LBA
            commandBlock->CommandBytes[2] = ((sectorLba >> 56) & 0xFF);
            commandBlock->CommandBytes[3] = ((sectorLba >> 48) & 0xFF);
            commandBlock->CommandBytes[4] = ((sectorLba >> 40) & 0xFF);
            commandBlock->CommandBytes[5] = ((sectorLba >> 32) & 0xFF);
            commandBlock->CommandBytes[6] = ((sectorLba >> 24) & 0xFF);
            commandBlock->CommandBytes[7] = ((sectorLba >> 16) & 0xFF);
            commandBlock->CommandBytes[8] = ((sectorLba >> 8) & 0xFF);
            commandBlock->CommandBytes[9] = (sectorLba & 0xFF);

            // Sector Count
            commandBlock->CommandBytes[10] = ((NumSectors >> 24) & 0xFF);
            commandBlock->CommandBytes[11] = ((NumSectors >> 16) & 0xFF);
            commandBlock->CommandBytes[12] = ((NumSectors >> 8) & 0xFF);
            commandBlock->CommandBytes[13] = (NumSectors & 0xFF);
        } break;
        default:
            break;
    }
}

// Checks the bulk endpoints, resets the bulk-only interface and resets the
// controller's side of both bulk endpoints, so both sides start the data
// toggles at DATA0. Each failure is logged once. A disk that leaves is not touched
// again, and OS_ECANCELLED is returned without a log line.
static oserr_t
__Initialize(
        _In_ MSDDevice_t* device)
{
    struct __RecoveryFailure failure;
    oserr_t                  oserr;

    // Sanitize found endpoints
    if (device->In == NULL || device->Out == NULL) {
        ERROR("MSD device %u: the interface has no bulk-in or no bulk-out endpoint", device->Device->Base.Id);
        return OS_ENOTSUPPORTED;
    }

    oserr = __ResetBulk(device, &failure);
    if (oserr == OS_ECANCELLED || MsdDeviceIsLeaving(device)) {
        return OS_ECANCELLED;
    }
    if (oserr != OS_EOK) {
        ERROR("MSD device %u: %s failed (transfer code %u)", device->Device->Base.Id, failure.Request, failure.Code);
        return oserr;
    }

    // Reset data toggles for bulk-endpoints
    oserr = UsbEndpointReset(
        &device->Device->DeviceContext,
        (uint8_t)(device->In->Address & (USB_ENDPOINT_ADDRESS_IN | 0x0F))
    );
    if (oserr == OS_ENOENT || MsdDeviceIsLeaving(device)) {
        return OS_ECANCELLED;
    }
    if (oserr != OS_EOK) {
        ERROR("MSD device %u: the controller's reset of bulk-in failed: %u", device->Device->Base.Id, oserr);
        return oserr;
    }

    oserr = UsbEndpointReset(
        &device->Device->DeviceContext,
        (uint8_t)(device->Out->Address & (USB_ENDPOINT_ADDRESS_IN | 0x0F))
    );
    if (oserr == OS_ENOENT || MsdDeviceIsLeaving(device)) {
        return OS_ECANCELLED;
    }
    if (oserr != OS_EOK) {
        ERROR("MSD device %u: the controller's reset of bulk-out failed: %u", device->Device->Base.Id, oserr);
    }
    return oserr;
}

// The length of a valid status block (CSW) in bytes.
#define __CSW_LENGTH 13

// Checks a received status block (CSW). It is valid when it is 13 bytes
// long, has the CSW signature and carries the tag of the command block that
// was sent (bulk-only transport 6.3). A status block that is not valid, or a
// phase error, is logged once here.
static enum USBTransferCode
__VerifyCSWStatus(
        _In_ MSDDevice_t*        device,
        _In_ MsdCommandStatus_t* csw,
        _In_ size_t              length)
{
    const char* command = MSDCommandName(device->CommandBlock->CommandBytes[0]);

    if (length != __CSW_LENGTH) {
        ERROR("MSD device %u: %s status stage: status block of %u bytes instead of %u",
              device->Descriptor.DeviceID, command, (unsigned int)length, __CSW_LENGTH);
        return USBTRANSFERCODE_INVALID;
    }

    // Check for phase errors
    if (csw->Status == MSD_CSW_PHASE_ERROR) {
        ERROR("MSD device %u: %s status stage: phase error (status 2)", device->Descriptor.DeviceID, command);
        return USBTRANSFERCODE_INVALID;
    }

    // Sanitize signature/data integrity
    if (csw->Signature != MSD_CSW_OK_SIGNATURE) {
        ERROR("MSD device %u: %s status stage: invalid signature 0x%x",
              device->Descriptor.DeviceID, command, csw->Signature);
        return USBTRANSFERCODE_INVALID;
    }
    
    // The tag must be the one of this command block. An old status block
    // has the tag of an earlier command.
    if (csw->Tag != device->CommandBlock->Tag) {
        ERROR("MSD device %u: %s status stage: tag 0x%x, expected 0x%x",
              device->Descriptor.DeviceID, command, csw->Tag, device->CommandBlock->Tag);
        return USBTRANSFERCODE_INVALID;
    }

    // Status 1 (command failed) is how the device reports CHECK CONDITION,
    // for example a unit attention after a reset or a drive without a
    // medium. The transport worked. The device holds sense data that
    // tells why. Nothing is logged here: the caller sees the failure with
    // the status block (CSW) still in device->StatusBlock, and must send
    // REQUEST SENSE next to read and clear the sense data.
    if (csw->Status == MSD_CSW_FAIL) {
        return USBTRANSFERCODE_INVALID;
    }

    // Any other value is not defined by the bulk-only specification
    if (csw->Status != MSD_CSW_OK) {
        ERROR("MSD device %u: %s status stage: undefined status 0x%x",
              device->Descriptor.DeviceID, command, csw->Status);
        return USBTRANSFERCODE_INVALID;
    }

    // Everything should be fine
    return USBTRANSFERCODE_SUCCESS;
}

static oserr_t
__SendCommand(
        _In_  MSDDevice_t*          device,
        _In_  uint8_t               scsiCommand,
        _In_  uint64_t              sectorStart,
        _In_  size_t                dataLength,
        _Out_ enum USBTransferCode* transferCodeOut)
{
    enum USBTransferCode transferCode;
    USBTransfer_t        CommandStage;
    size_t               bytesTransferred;
    oserr_t              oserr;

    TRACE("__SendCommand(Command %u, Start %u, Length %u)",
          scsiCommand, LODWORD(sectorStart), dataLength);

    // Construct our command build the usb transfer
    __ConstructSCSICommand(
            device->CommandBlock,
            scsiCommand,
            sectorStart,
            dataLength,
            (uint16_t)device->Descriptor.SectorSize
    );

    UsbTransferInitialize(
            &CommandStage,
            &device->Device->DeviceContext,
            device->Out,
            USBTRANSFER_TYPE_BULK,
            USBTRANSFER_DIRECTION_OUT,
            0,
            BufferPoolHandle(UsbRetrievePool()),
            BufferPoolOffset(UsbRetrievePool(), device->CommandBlock),
            sizeof(MsdCommandBlock_t)
    );

    oserr = MSDTransferQueue(
        device,
        &CommandStage,
        &transferCode,
        &bytesTransferred
    );
    if (oserr != OS_EOK || transferCode != USBTRANSFERCODE_SUCCESS) {
        // A device that stalls the command block needs the full reset
        // recovery before it takes another command.
        if (oserr == OS_EOK && transferCode == USBTRANSFERCODE_STALL) {
            oserr = __RecoverStage(device, "command stage", oserr, transferCode);
        } else {
            __LogStageFailure(device, "command stage", oserr, transferCode, NULL);
        }

        // The controller did not give the command block back after the
        // cancel and may still read it. It is kept out of the pool for good,
        // and the device cannot send another command.
        if (oserr == OS_EINPROGRESS) {
            device->CommandBlock = NULL;
        }
    }
    *transferCodeOut = transferCode;
    return oserr;
}

static oserr_t
__ReadData(
        _In_  MSDDevice_t*          device,
        _In_  uuid_t                bufferHandle,
        _In_  size_t                bufferOffset,
        _In_  size_t                dataLength,
        _Out_ enum USBTransferCode* transferCodeOut,
        _Out_ size_t*               bytesRead)
{
    struct __RecoveryFailure failure;
    enum USBTransferCode     transferCode;
    USBTransfer_t            dataStage;
    oserr_t                  oserr;
    TRACE("__ReadData(length=%u)", dataLength);

    UsbTransferInitialize(
        &dataStage,
        &device->Device->DeviceContext,
        device->In,
        USBTRANSFER_TYPE_BULK,
        USBTRANSFER_DIRECTION_IN,
        0,
        bufferHandle,
        bufferOffset,
        dataLength
    );

    oserr = MSDTransferQueue(
        device,
        &dataStage,
        &transferCode,
        bytesRead
    );
    // A STALL in the data stage is how the device ends a command early, for
    // example when it fails the command (CHECK CONDITION). It is not logged
    // here. The host shall accept the data received and clear the Bulk-In
    // pipe. The caller then reads the status block (CSW), which tells how the
    // command ended. A failed recovery is logged here and passed on.
    if (oserr == OS_EOK && transferCode == USBTRANSFERCODE_STALL) {
        TRACE("__ReadData: data stage stalled, clearing bulk-in");
        oserr = __ResetRecovery(device, BULK_RESET_IN, &failure);
        if (oserr != OS_EOK && oserr != OS_ECANCELLED) {
            __LogStageFailure(device, "data stage", OS_EOK, transferCode, &failure);
        }
    } else if (oserr == OS_ETIMEOUT || oserr == OS_EINPROGRESS) {
        // A transfer that ran out of time ends the command. During the start the device
        // is not used again. After it, __EndCommand does the recovery.
        __LogStageFailure(device, "data stage", oserr, transferCode, NULL);
    } else if (oserr != OS_ECANCELLED && (oserr != OS_EOK || transferCode != USBTRANSFERCODE_SUCCESS)) {
        // Fatal error
        oserr = __RecoverStage(device, "data stage", oserr, transferCode);
    }
    *transferCodeOut = transferCode;
    return oserr;
}

static oserr_t
__WriteData(
        _In_  MSDDevice_t*          device,
        _In_  uuid_t                bufferHandle,
        _In_  size_t                bufferOffset,
        _In_  size_t                dataLength,
        _Out_ enum USBTransferCode* transferCodeOut,
        _Out_ size_t*               bytesWrittenOut)
{
    struct __RecoveryFailure failure;
    enum USBTransferCode     transferCode;
    USBTransfer_t            DataStage;
    oserr_t                  oserr;
    TRACE("__WriteData(length=%u)", dataLength);

    // Perform the data-stage
    UsbTransferInitialize(
        &DataStage,
        &device->Device->DeviceContext,
        device->Out,
        USBTRANSFER_TYPE_BULK,
        USBTRANSFER_DIRECTION_OUT,
        0,
        bufferHandle,
        bufferOffset,
        dataLength
    );

    oserr = MSDTransferQueue(
        device,
        &DataStage,
        &transferCode,
        bytesWrittenOut
    );
    if (oserr != OS_EOK) {
        __LogStageFailure(device, "data stage", oserr, transferCode, NULL);
        return oserr;
    }

    // A STALL in the data stage is how the device ends a command early. It
    // is not logged here. The host shall clear the Bulk-Out pipe, and the
    // caller then reads the status block (CSW), which tells how the command
    // ended. A failed recovery is logged here and passed on.
    if (transferCode == USBTRANSFERCODE_STALL) {
        TRACE("__WriteData: data stage stalled, clearing bulk-out");
        oserr = __ResetRecovery(device, BULK_RESET_OUT, &failure);
        if (oserr != OS_EOK && oserr != OS_ECANCELLED) {
            __LogStageFailure(device, "data stage", OS_EOK, transferCode, &failure);
        }
    } else if (transferCode != USBTRANSFERCODE_SUCCESS) {
        oserr = __RecoverStage(device, "data stage", oserr, transferCode);
    }
    *transferCodeOut = transferCode;
    return oserr;
}

// Receives the status block (CSW) into device->StatusBlock. The block is
// cleared first, so an old status block is never read as the new one.
static oserr_t
__ReceiveStatus(
        _In_  MSDDevice_t*          device,
        _Out_ enum USBTransferCode* transferCodeOut,
        _Out_ size_t*               bytesTransferredOut)
{
    USBTransfer_t statusStage;

    memset(device->StatusBlock, 0, sizeof(MsdCommandStatus_t));
    UsbTransferInitialize(
            &statusStage,
            &device->Device->DeviceContext,
            device->In,
            USBTRANSFER_TYPE_BULK,
            USBTRANSFER_DIRECTION_IN,
            0,
            BufferPoolHandle(UsbRetrievePool()),
            BufferPoolOffset(UsbRetrievePool(), device->StatusBlock),
            sizeof(MsdCommandStatus_t)
    );

    return MSDTransferQueue(
        device,
        &statusStage,
        transferCodeOut,
        bytesTransferredOut
    );
}

static oserr_t
__GetStatus(
        _In_  MSDDevice_t*          device,
        _Out_ enum USBTransferCode* transferCodeOut)
{
    struct __RecoveryFailure failure;
    enum USBTransferCode     transferCode;
    size_t                   bytesTransferred = 0;
    oserr_t                  oserr;
    TRACE("__GetStatus()");

    oserr = __ReceiveStatus(device, &transferCode, &bytesTransferred);

    // On a STALL condition receiving the CSW, then:
    // The host shall clear the Bulk-In pipe.
    // The host shall again attempt to receive the CSW.
    // This is done once. A second STALL ends the command below.
    if (oserr == OS_EOK && transferCode == USBTRANSFERCODE_STALL) {
        oserr = __ResetRecovery(device, BULK_RESET_IN, &failure);
        if (oserr != OS_EOK) {
            if (oserr != OS_ECANCELLED) {
                __LogStageFailure(device, "status stage", OS_EOK, transferCode, &failure);
            }
            *transferCodeOut = transferCode;
            return oserr;
        }
        oserr = __ReceiveStatus(device, &transferCode, &bytesTransferred);
    }

    // Sanitize for any transport errors
    if (oserr != OS_EOK || transferCode != USBTRANSFERCODE_SUCCESS) {
        // A device that stalls the status block twice needs the full reset
        // recovery before it takes another command.
        if (oserr == OS_EOK && transferCode == USBTRANSFERCODE_STALL) {
            oserr = __RecoverStage(device, "status stage", oserr, transferCode);
        } else {
            __LogStageFailure(device, "status stage", oserr, transferCode, NULL);
        }

        // The controller did not give the status block back after the
        // cancel and may still write it. It is kept out of the pool for good,
        // and the device cannot receive another status block.
        if (oserr == OS_EINPROGRESS) {
            device->StatusBlock = NULL;
        }
        *transferCodeOut = transferCode;
        return oserr;
    }

    // If the host receives a CSW which is not valid,
    // then the host shall perform a Reset Recovery. If the host receives
    // a CSW which is not meaningful, then the host may perform a Reset Recovery.
    *transferCodeOut = __VerifyCSWStatus(device, device->StatusBlock, bytesTransferred);
    return oserr;
}

static oserr_t
__Recover(
        _In_  MSDDevice_t* device,
        _Out_ const char** failedRequestOut)
{
    struct __RecoveryFailure failure;
    oserr_t                  oserr;

    oserr = __ResetRecovery(device, BULK_RESET_ALL, &failure);
    if (oserr != OS_EOK && oserr != OS_ECANCELLED) {
        TRACE("__Recover: %s failed (code %u)", failure.Request, failure.Code);
        *failedRequestOut = failure.Request;
    }
    return oserr;
}

MSDOperations_t BulkOperations = {
        __Initialize,
        __SendCommand,
        __ReadData,
        __WriteData,
        __GetStatus,
        __Recover
};
