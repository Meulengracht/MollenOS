/**
 * Copyright 2017, Philip Meulengracht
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
 * Advanced Host Controller Interface Driver
 * TODO:
 *    - Port Multiplier Support
 *    - Power Management
 */

//#define __TRACE

#include <assert.h>
#include <ddk/storage/convert.h>
#include <os/syslog.h>
#include <internal/_utils.h>
#include <os/memory.h>
#include <os/services/lookup.h>
#include "manager.h"

#include <ctt_storage_service_server.h>
#include <sys_storage_service_client.h>

extern int __crt_get_server_iod(void);

// IDENTIFY DEVICE fields for the volatile write cache (ATA8-ACS, IDENTIFY
// DEVICE data). Words 82 and 83 hold valid data only when bits 15:14 of word
// 83 are 01, and words 85 to 87 only when bits 15:14 of word 87 are 01.
#define __IDENTIFY_VALID_MASK          0xC000
#define __IDENTIFY_VALID               0x4000
// Word 82 bit 5: the device has a volatile write cache. Word 85 bit 5: the
// cache is turned on.
#define __IDENTIFY_WRITE_CACHE         (1 << 5)
// Word 83 bit 13: FLUSH CACHE EXT is supported. Word 86 bit 13 repeats it.
#define __IDENTIFY_FLUSH_CACHE_EXT     (1 << 13)

static list_t devices        = LIST_INIT;
static uuid_t g_nextDeviceId = 0;
static size_t g_frameSize;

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
AhciManagerInitialize(void)
{
    TRACE("AhciManagerInitialize()");
    g_frameSize = MemoryPageSize();
    return OS_EOK;
}

static void
AhciManagerDestroyDevice(
        _In_ element_t* element,
        _In_ void*      context)
{

}

void
AhciManagerDestroy(void)
{
    list_clear(&devices, AhciManagerDestroyDevice, NULL);
}

size_t
AhciManagerGetFrameSize(void)
{
    return g_frameSize;
}

AhciDevice_t*
AhciManagerGetDevice(
        _In_ uuid_t deviceId)
{
    return list_find_value(&devices, (void*)(uintptr_t)deviceId);
}

static AhciDevice_t* __CreateInitialDevice(
    _In_ AhciController_t* controller,
    _In_ AhciPort_t*       port,
    _In_ DeviceType_t      deviceType)
{
    AhciDevice_t* device;
    uuid_t        deviceId;

    TRACE("__CreateInitialDevice(controller=0x%" PRIxIN ", port=0x%" PRIxIN ", deviceType=%u)",
          controller, port, deviceType);

    device = (AhciDevice_t*)malloc(sizeof(AhciDevice_t));
    if (!device) {
        return NULL;
    }

    deviceId = g_nextDeviceId++;

    memset(device, 0, sizeof(AhciDevice_t));
    ELEMENT_INIT(&device->header, (uintptr_t)deviceId, device);
    device->Descriptor.DeviceID = deviceId;
    device->Controller = controller;
    device->Port       = port;
    device->Type       = deviceType;

    // Set initial addressing mode + initial values
    device->AddressingMode = 1;
    device->SectorSize     = 512;
    return device;
}

oserr_t
AhciManagerRegisterDevice(
    _In_ AhciController_t* controller,
    _In_ AhciPort_t*       port,
    _In_ uint32_t          signature)
{
    AhciDevice_t* ahciDevice;
    DeviceType_t  deviceType;
    oserr_t    osStatus;

    TRACE("AhciManagerRegisterDevice(controller=0x%" PRIxIN ", port=0x%" PRIxIN ", signature=0x%x)",
          controller, port, signature);
    
    switch (signature) {
        case SATA_SIGNATURE_ATA: {
            deviceType = DeviceATA;
        } break;
        case SATA_SIGNATURE_ATAPI: {
            deviceType = DeviceATAPI;
        } break;
        
        // We don't support these device types yet
        case SATA_SIGNATURE_SEMB:
        case SATA_SIGNATURE_PM:
        default: {
            WARNING("AhciManagerRegisterDevice unsupported device type 0x%x on port %i",
                    signature, port->Id);
            return OS_ENOTSUPPORTED;
        };
    }

    ahciDevice = __CreateInitialDevice(controller, port, deviceType);
    if (!ahciDevice) {
        ERROR("AhciManagerRegisterDevice ahciDevice was null");
        return OS_EOOM;
    }

    osStatus = AhciTransactionControlCreate(ahciDevice, AtaPIOIdentifyDevice,
                                            sizeof(ATAIdentify_t), STORAGE_OPERATION_READ);
    if (osStatus != OS_EOK) {
        ERROR("AhciManagerRegisterDevice osStatus=%u", osStatus);
        free(ahciDevice);
        return osStatus;
    }

    list_append(&devices, &ahciDevice->header);
    return OS_EOK;
}

// The register and unregister requests are sent without waiting for filed's
// result. Both can be sent from the interrupt handler, which runs in the module
// main loop. That loop is also the only place that reads IPC responses, so
// waiting there would never finish. The request is abandoned right after it
// is sent, so the client does not keep the response around.
static void
__RegisterStorage(
        _In_ uuid_t       ProtocolServerId,
        _In_ uuid_t       DeviceId,
        _In_ unsigned int Flags)
{
    int                      status;
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());

    status = sys_storage_register(GetGrachtClient(), &msg.base, ProtocolServerId, DeviceId, Flags);
    if (status) {
        ERROR("__RegisterStorage failed to send register for device %u: %i", DeviceId, status);
        return;
    }

    status = gracht_client_abandon(GetGrachtClient(), &msg.base);
    if (status) {
        WARNING("__RegisterStorage failed to drop the register result for device %u: %i", DeviceId, status);
    }
}

static void
__UnregisterStorage(
        _In_ uuid_t                             deviceId,
        _In_ enum sys_storage_unregister_reason reason)
{
    int                      status;
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());

    status = sys_storage_unregister(
        GetGrachtClient(),
        &msg.base,
        GetNativeHandle(__crt_get_server_iod()),
        deviceId,
        reason
    );
    if (status) {
        ERROR("__UnregisterStorage failed to send unregister for device %u: %i", deviceId, status);
        return;
    }

    status = gracht_client_abandon(GetGrachtClient(), &msg.base);
    if (status) {
        WARNING("__UnregisterStorage failed to drop the unregister result for device %u: %i", deviceId, status);
    }
}

void
AhciManagerUnregisterDevice(
    _In_ AhciController_t*                  controller,
    _In_ AhciPort_t*                        port,
    _In_ enum sys_storage_unregister_reason reason)
{
    AhciDevice_t* device = NULL;
    
    // Lookup device based on controller/port
    foreach(element, &devices) {
        AhciDevice_t* ahciDevice = (AhciDevice_t*)element->value;
        if (ahciDevice->Port == port) {
            device = ahciDevice;
            break;
        }
    }
    
    // Ports without a connected device still have DMA tables to clean up.
    if (device == NULL) {
        return;
    }
    __UnregisterStorage(device->Descriptor.DeviceID, reason);
    list_remove(&devices, &device->header);
    free(device);
}

// Decides how a flush reaches the write cache. Only a cache that is turned
// on (word 85) can hold writes that are not on the media yet, so a device
// whose cache is off, or that does not report it, needs no flush command.
// FLUSH CACHE EXT is used only with 48-bit addressing, the same condition
// that selects the EXT read and write commands. A device with the cache on
// gets FLUSH CACHE otherwise, even when word 83 bit 12 does not list it. An
// old device that rejects the command then fails the flush, instead of the
// driver reporting data as stored that may still be in the cache.
static AhciWriteCache_t
__GetWriteCache(
    _In_ const ATAIdentify_t* identify,
    _In_ int                  addressingMode)
{
    if ((identify->CommandSetSupport1 & __IDENTIFY_VALID_MASK) != __IDENTIFY_VALID ||
        (identify->CommandSetEnabled2 & __IDENTIFY_VALID_MASK) != __IDENTIFY_VALID) {
        return AhciWriteCacheNone;
    }

    if (!(identify->CommandSetSupport0 & __IDENTIFY_WRITE_CACHE) ||
        !(identify->CommandSetEnabled0 & __IDENTIFY_WRITE_CACHE)) {
        return AhciWriteCacheNone;
    }

    if (addressingMode == AHCI_DEVICE_MODE_LBA48 &&
        (identify->CommandSetSupport1 & __IDENTIFY_FLUSH_CACHE_EXT)) {
        return AhciWriteCacheFlushExt;
    }
    return AhciWriteCacheFlush;
}

static void
HandleIdentifyCommand(
    _In_ AhciDevice_t* device)
{
    ATAIdentify_t* deviceInformation =
        (ATAIdentify_t*)DMABufferData(device->Port->Dma.InternalBuffer);

    // Flip the data in the strings as it's inverted
    __flipbuffer(deviceInformation->SerialNo, 20);
    __flipbuffer(deviceInformation->ModelNo, 40);
    __flipbuffer(deviceInformation->FWRevision, 8);

    TRACE("HandleIdentifyCommand(%s)", &deviceInformation->ModelNo[0]);

    // Set capabilities
    if (deviceInformation->Capabilities0 & (1 << 0)) {
        device->HasDMAEngine = 1;
    }

    // Check addressing mode supported
    // Check that LBA is supported
    if (deviceInformation->Capabilities0 & (1 << 1)) {
        device->AddressingMode = 1; // LBA28
        if (deviceInformation->CommandSetSupport1 & (1 << 10)) {
            device->AddressingMode = 2; // LBA48
        }
    }
    else {
        device->AddressingMode = 0; // CHS
    }

    device->WriteCache = __GetWriteCache(deviceInformation, device->AddressingMode);
    TRACE("HandleIdentifyCommand write cache %u", device->WriteCache);

    // ATA LBAs and request lengths use logical sectors. Word 106 is valid
    // only when bits 15:14 are 01; bit 12 then selects words 117:118.
    // The physical-sector ratio in bits 3:0 must not change this unit.
    if ((deviceInformation->SectorSize & 0xD000) == 0x5000 &&
        deviceInformation->WordsPerLogicalSector > 256 &&
        deviceInformation->WordsPerLogicalSector <= UINT32_MAX / 2) {
        device->SectorSize = (size_t)deviceInformation->WordsPerLogicalSector * 2;
    }
    else {
        device->SectorSize = 512;
    }

    // Now, get the number of sectors for this particular disk
    if (deviceInformation->SectorCountLBA48 != 0) {
        device->SectorCount = deviceInformation->SectorCountLBA48;
    }
    else {
        device->SectorCount = deviceInformation->SectorCountLBA28;
    }

    // At this point the ahcidisk structure is filled,
    // and we can continue to fill out the descriptor
    memset(&device->Descriptor, 0, sizeof(StorageDescriptor_t));
    
    device->Descriptor.DeviceID    = (uuid_t)(uintptr_t)device->header.key;
    device->Descriptor.DriverID    = UUID_INVALID;
    device->Descriptor.Flags       = 0;
    device->Descriptor.SectorCount = device->SectorCount;
    device->Descriptor.SectorSize  = device->SectorSize;

    // Copy string data
    memcpy(&device->Descriptor.Model[0], (const void*)&deviceInformation->ModelNo[0], 40);
    memcpy(&device->Descriptor.Serial[0], (const void*)&deviceInformation->SerialNo[0], 20);
    __RegisterStorage(GetNativeHandle(__crt_get_server_iod()), device->Descriptor.DeviceID, device->Descriptor.Flags);
}

void
AhciManagerHandleControlResponse(
    _In_ AhciPort_t*        port,
    _In_ AhciTransaction_t* transaction)
{
    AhciDevice_t* device = NULL;
    
    // Lookup device based on controller/port
    foreach(element, &devices) {
        AhciDevice_t* i = (AhciDevice_t*)element->value;
        if (i->Port == port) {
            device = i;
            break;
        }
    }
    assert(device != NULL);
    
    switch (transaction->Command) {
        case AtaPIOIdentifyDevice: {
            HandleIdentifyCommand(device);
        } break;
        
        default: {
            WARNING("Unsupported ATA command 0x%x", transaction->Command);
        } break;
    }
}

void ctt_storage_stat_invocation(struct gracht_message* message, const uuid_t deviceId)
{
    struct sys_disk_descriptor gdescriptor = { 0 };
    oserr_t                 status = OS_ENOENT;
    AhciDevice_t*              device = AhciManagerGetDevice(deviceId);
    if (device) {
        to_sys_disk_descriptor_ddk(&device->Descriptor, &gdescriptor);
        status = OS_EOK;
    }
    
    ctt_storage_stat_response(message, status, &gdescriptor);
}
