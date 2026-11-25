/**
 * Copyright, Philip Meulengracht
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
 * Copies RP1 firmware descriptions into records owned by the device manager.
 * 
 */

//#define __TRACE

#include <bus/rp1/rp1.h>
#include <bus/rp1/child.h>
#include <bus/pci/device.h>
#include <core/publication.h>
#include <ddk/devices/platform.h>
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

static oserr_t
__Rp1PublishChild(
    _InOut_ struct DmPublicationGroup* group,
    _In_    uuid_t                     parentId,
    _InOut_ struct Rp1Child*           child)
{
    DmDeviceRegistration_t registration = { .Kind = DmDeviceDescriptionPlatform };
    PlatformDevice_t*           device;
    const struct FdtRp1Device*  firmware = &child->Firmware;
    oserr_t                     status;
    unsigned int                i;

    TRACE("__Rp1PublishChild(node=%u)", firmware->NodeOffset);
    
    // The full description must fit in the destination arrays. Reject larger
    // descriptions before copying hardware names, register ranges or interrupts.
    if (firmware->CompatibleLength > PLATFORM_DEVICE_MAX_COMPATIBLES ||
        firmware->RegisterCount > PLATFORM_DEVICE_MAX_REGISTERS ||
        firmware->InterruptCount > PLATFORM_DEVICE_MAX_INTERRUPTS) {
        WARNING("__Rp1PublishChild: node %u exceeds platform resource capacity", firmware->NodeOffset);
        return OS_ENOTSUPPORTED;
    }
    
    // Allocate the device manager's record separately from the RP1 child list.
    device = calloc(1, sizeof(PlatformDevice_t));
    if (device == NULL) {
        ERROR("__Rp1PublishChild: node %u device allocation failed", firmware->NodeOffset);
        return OS_EOOM;
    }
    device->Base.Length = sizeof(PlatformDevice_t);
    device->Base.ParentId = parentId;
    
    // Copy the name from firmware so the device record remains valid after
    // the firmware mapping is released.
    device->Base.Identification.Description = strdup(firmware->Name);
    if (device->Base.Identification.Description == NULL) {
        ERROR("__Rp1PublishChild: node %u description allocation failed", firmware->NodeOffset);
        free(device);
        return OS_EOOM;
    }
    
    device->Version = PLATFORM_DEVICE_VERSION;
    
    // The PCI publication group delays driver binding until hardware setup finishes.
    device->Pending = 0;
    device->FirmwareNode = firmware->NodeOffset;
    device->CompatibleLength = firmware->CompatibleLength;
    memcpy(device->Compatibles, firmware->Compatible, firmware->CompatibleLength);
    device->RegisterCount = firmware->RegisterCount;
    
    for (i = 0; i < firmware->RegisterCount; i++) {
        device->Registers[i].Base = firmware->Registers[i].Base;
        device->Registers[i].Length = firmware->Registers[i].Length;
    }
    
    device->InterruptCount = firmware->InterruptCount;
    for (i = 0; i < firmware->InterruptCount; i++) {
        device->Interrupts[i].Controller = firmware->Interrupts[i].Controller;
        device->Interrupts[i].Number = firmware->Interrupts[i].Number;
        device->Interrupts[i].Type = firmware->Interrupts[i].Type;
    }
    
    // Defer driver binding until the PCI code has added every device record.
    // If an addition fails, the records can be removed before drivers start.
    registration.Description = &device->Base;
    registration.Bus.Operations = &g_rp1ChildBusOperations;
    registration.Bus.Context = child;
    
    status = DmPublicationAdd(group, &registration, 1, &child->DeviceId);
    if (status != OS_EOK) {
        ERROR("__Rp1PublishChild: node %u registration failed (%u)",
              firmware->NodeOffset, status);
        // The device manager did not accept the record, so free it and its name.
        free(device->Base.Identification.Description);
        free(device);
        return status;
    }
    TRACE("__Rp1PublishChild: node %u described; driver binding deferred", firmware->NodeOffset);
    return OS_EOK;
}

oserr_t
Rp1BusPublish(
    _InOut_ struct Rp1Bus*             bus,
    _In_    const struct PciDevice*    endpoint,
    _InOut_ struct DmPublicationGroup* group)
{
    struct Rp1Child* child;
    oserr_t          status;

    TRACE("Rp1BusPublish(bus=%p)", bus);
    // Register the RP1 PCI device first so each child can refer to its device ID.
    if (endpoint->DeviceId == UUID_INVALID) {
        WARNING("Rp1BusPublish: parent endpoint is not registered");
        return OS_EINVALPARAMS;
    }
    
    // The endpoint must match the attachment's parent. Existing references keep
    // that PCI device available while the children are in use.
    if (bus->Parent != endpoint) {
        WARNING("Rp1BusPublish: endpoint does not own this RP1 attachment");
        return OS_EINVALPARAMS;
    }

    for (child = bus->Children; child != NULL; child = child->Next) {
        status = __Rp1PublishChild(group, endpoint->DeviceId, child);
        // The registration group tracks entries already added, so the PCI code
        // can remove them all on failure before any drivers have started.
        if (status != OS_EOK) {
            TRACE("Rp1BusPublish: stopped at child %u (%u)", child->Firmware.NodeOffset, status);
            return status;
        }
    }
    return OS_EOK;
}
