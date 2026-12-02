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

oserr_t
MSDDeviceInitialize(
        _In_ MSDDevice_t* device)
{
    if (!g_protocolOperations[device->Protocol]) {
        ERROR("Support is not implemented for the protocol.");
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
    if (oserr != OS_EOK || transferCode != USBTRANSFERCODE_SUCCESS) {
        ERROR("__ExecuteCommand: failed to send the CBW command, transfer-code %u/%u", oserr, transferCode);
        *transferCodeOut = transferCode;
        return oserr;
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

        if (transferCode != USBTRANSFERCODE_SUCCESS && transferCode != USBTRANSFERCODE_STALL) {
            ERROR("__ExecuteCommand: failed to transfer data, skipping status stage");
            *transferCodeOut = transferCode;
            return OS_EOK;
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

        bytesLeft -= bytesTransferred;
        bufferOffset += bytesTransferred;
    }
    return device->Operations->GetStatus(device, transferCodeOut);
}

// Sends REQUEST SENSE and copies the sense data into senseOut. After a
// failed command this must be the next command, because the device keeps
// the sense data of the failure only until the next command arrives.
static oserr_t
__ReadSense(
        _In_  MSDDevice_t* device,
        _Out_ ScsiSense_t* senseOut)
{
    ScsiSense_t*         senseBlock = NULL;
    enum USBTransferCode transferCode;
    oserr_t              oserr;
    oserr_t              freeStatus;

    oserr = BufferPoolAllocate(
            UsbRetrievePool(),
            sizeof(ScsiSense_t),
            (void**)&senseBlock
    );
    if (oserr != OS_EOK) {
        ERROR("__ReadSense: failed to allocate buffer (sense)");
        return oserr;
    }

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
    if (oserr != OS_EOK) {
        ERROR("__ReadSense: failed to send the sense command: %u", oserr);
    } else if (transferCode != USBTRANSFERCODE_SUCCESS) {
        ERROR("__ReadSense: sense command failed, transfer-code %u", transferCode);
        oserr = OS_EDEVFAULT;
    } else {
        memcpy(senseOut, senseBlock, sizeof(ScsiSense_t));
    }

    freeStatus = BufferPoolFree(UsbRetrievePool(), (void*)senseBlock);
    if (freeStatus != OS_EOK) {
        WARNING("__ReadSense: failed to free the sense buffer: %u", freeStatus);
    }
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

static oserr_t
__RequestSenseReady(
        MSDDevice_t* device)
{
    ScsiSense_t          sense;
    int                  responseCode;
    enum USBTransferCode transferCode;
    oserr_t              oserr;

    TRACE("MsdPrepareDevice()");

    // Don't use test-unit-ready for UFI
    if (device->Protocol != ProtocolCB && device->Protocol != ProtocolCBI) {
        oserr = __ExecuteCommand(
                device,
                STORAGE_OPERATION_READ,
                SCSI_TEST_UNIT_READY,
                0,
                0,
                0,
                0,
                &transferCode
        );
        if (oserr != OS_EOK || transferCode != USBTRANSFERCODE_SUCCESS) {
            ERROR("MsdPrepareDevice: Failed to perform test-unit-ready command");
            device->IsReady = 0;
            return oserr;
        }
    }

    // Now request the sense-status
    oserr = __ReadSense(device, &sense);
    if (oserr != OS_EOK) {
        ERROR("MsdPrepareDevice: failed to perform sense command");
        device->IsReady = 0;
        return oserr;
    }

    // Extract sense-codes and key
    responseCode = SCSI_SENSE_RESPONSECODE(sense.ResponseStatus);

    // Must be either 0x70, 0x71, 0x72, 0x73
    if (responseCode >= 0x70 && responseCode <= 0x73) {
        TRACE("Sense Status: %s", g_senseKeys[SCSI_SENSE_KEY(sense.Flags)]);
    } else {
        ERROR("Invalid Response Code: 0x%x", responseCode);
        device->IsReady = 0;
        return OS_EUNKNOWN;
    }

    // Mark ready and return
    device->IsReady = 1;
    return OS_EOK;
}

static oserr_t
__ReadCapabilities(
        _In_ MSDDevice_t* device)
{
    StorageDescriptor_t* descriptor = &device->Descriptor;
    uint32_t*            capabilitesPointer = NULL;
    oserr_t              oserr;
    enum USBTransferCode transferCode;

    oserr = BufferPoolAllocate(
            UsbRetrievePool(),
            sizeof(ScsiExtendedCaps_t),
            (void**)&capabilitesPointer
    );
    if (oserr != OS_EOK) {
        ERROR("__ReadCapabilities: failed to allocate buffer");
        return oserr;
    }

    oserr = __ExecuteCommand(
            device,
            STORAGE_OPERATION_READ,
            SCSI_READ_CAPACITY,
            0,
            BufferPoolHandle(UsbRetrievePool()),
            BufferPoolOffset(UsbRetrievePool(), capabilitesPointer),
            8,
            &transferCode
    );
    if (oserr != OS_EOK || transferCode != USBTRANSFERCODE_SUCCESS) {
        BufferPoolFree(UsbRetrievePool(), (void*)capabilitesPointer);
        return oserr;
    }

    // If the size equals max, then we need to use extended
    // capabilities
    if (capabilitesPointer[0] == 0xFFFFFFFF) {
        ScsiExtendedCaps_t* extendedCaps = (ScsiExtendedCaps_t*)capabilitesPointer;

        // Perform extended-caps read command
        oserr = __ExecuteCommand(
                device,
                STORAGE_OPERATION_READ,
                SCSI_READ_CAPACITY_16,
                0,
                BufferPoolHandle(UsbRetrievePool()),
                BufferPoolOffset(UsbRetrievePool(), capabilitesPointer),
                sizeof(ScsiExtendedCaps_t),
                &transferCode
        );
        if (oserr != OS_EOK || transferCode != USBTRANSFERCODE_SUCCESS) {
            BufferPoolFree(UsbRetrievePool(), (void*)capabilitesPointer);
            return oserr;
        }

        // Capabilities are returned in reverse byte-order
        descriptor->SectorCount = rev64(extendedCaps->SectorCount) + 1;
        descriptor->SectorSize = rev32(extendedCaps->SectorSize);
        TRACE("__ReadCapabilities: sectorCount=%llu, sectorSize=%u", descriptor->SectorCount,
              descriptor->SectorSize);
        device->IsExtended = 1;
        BufferPoolFree(UsbRetrievePool(), (void*)capabilitesPointer);
        return OS_EOK;
    }

    // Capabilities are returned in reverse byte-order
    descriptor->SectorCount = (uint64_t)rev32(capabilitesPointer[0]) + 1;
    descriptor->SectorSize = rev32(capabilitesPointer[1]);
    TRACE("__ReadCapabilities: sectorCount=%llu, sectorSize=%u",
          descriptor->SectorCount, descriptor->SectorSize);
    BufferPoolFree(UsbRetrievePool(), (void*)capabilitesPointer);
    return OS_EOK;
}

oserr_t
MSDDeviceStart(
        _In_ MSDDevice_t* device)
{
    enum USBTransferCode transferCode;
    ScsiInquiry_t*       inquiryData = NULL;
    int                  i;
    oserr_t              oserr;

    // How many iterations of device-ready?
    // Floppys need a lot longer to spin up
    i = (device->Protocol != ProtocolCB && device->Protocol != ProtocolCBI) ? 30 : 3;

    oserr = BufferPoolAllocate(
            UsbRetrievePool(),
            sizeof(ScsiInquiry_t),
            (void**)&inquiryData
    );
    if (oserr != OS_EOK) {
        ERROR("MSDDeviceStart: failed to allocate buffer");
        return OS_EUNKNOWN;
    }

    oserr = __ExecuteCommand(
            device,
            STORAGE_OPERATION_READ,
            SCSI_INQUIRY,
            0,
            BufferPoolHandle(UsbRetrievePool()),
            BufferPoolOffset(UsbRetrievePool(), inquiryData),
            sizeof(ScsiInquiry_t),
            &transferCode
    );
    if (oserr != OS_EOK || transferCode != USBTRANSFERCODE_SUCCESS) {
        ERROR("MSDDeviceStart: failed to perform the inquiry command on device: %u", transferCode);
        BufferPoolFree(UsbRetrievePool(), (void*)inquiryData);
        return oserr;
    }

    // Perform the Test-Unit Ready command
    while (device->IsReady == 0 && i != 0) {
        __RequestSenseReady(device);
        if (device->IsReady == 1) {
            break; 
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = 100 * NSEC_PER_MSEC }, NULL);
        i--;
    }

    // Sanitize the resulting ready state, we need it 
    // ready otherwise we can't use it
    if (!device->IsReady) {
        ERROR("MSDDeviceStart: failed to ready device");
        BufferPoolFree(UsbRetrievePool(), (void*)inquiryData);
        return OS_EUNKNOWN;
    }

    BufferPoolFree(UsbRetrievePool(), (void*)inquiryData);
    return __ReadCapabilities(device);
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

// Whether the last bulk-only command ended with a valid CSW that reports a
// failed command. Only then does the device hold sense data for it. A phase
// error, a CSW with a bad signature or tag, or a transfer error is not a
// rejected command.
static bool
__CommandFailedInStatus(
        _In_ MSDDevice_t* device)
{
    const MsdCommandStatus_t* status = device->StatusBlock;

    return device->Protocol == ProtocolBulk &&
           status->Signature == MSD_CSW_OK_SIGNATURE &&
           (status->Tag & 0xFFFFFF00) == MSD_TAG_SIGNATURE &&
           status->Status == MSD_CSW_FAIL;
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
