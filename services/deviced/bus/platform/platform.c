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
 */

#include <ddk/utils.h>
#include <core/io.h>
#include <firmware/bindings/ethernet.h>
#include <firmware/tree/node.h>
#include <stdlib.h>
#include <string.h>
#include <ddk/types/interrupt-pci.h>

#include "private.h"
#include "clock.h"
#include "controller.h"
#include "dma.h"
#include "enumerate.h"
#include "ethernet.h"
#include "interrupts.h"
#include "plan.h"
#include "prepare.h"
#include "regulator.h"
#include "supply.h"
#include "waiting.h"

static oserr_t
__PlatformAddReference(
    _In_ void* context)
{
    struct PlatformEntry* entry = context;
    struct PlatformBus*   bus = entry->Bus;
    oserr_t               status = OS_EOK;

    // References keep the saved records and I/O handles available to drivers.
    // Hold the lock while checking removal and updating the count, so removal
    // cannot start between these two operations.
    usched_mtx_lock(&bus->Lock);
    if (bus->State == PlatformBusRemoving) {
        // Reject new references once removal starts, since the saved records
        // may be destroyed.
        TRACE("__PlatformAddReference: node %u bus %u is being removed",
              entry->Firmware.FirmwareNode, bus->DeviceId);
        status = OS_EBUSY;
    } else {
        atomic_fetch_add(&bus->References, 1);
    }
    usched_mtx_unlock(&bus->Lock);
    return status;
}

static void
__PlatformRelease(
    _In_ void* context)
{
    struct PlatformEntry* entry = context;

    // The device is gone from the registry. If it worked as a GPIO or clock
    // controller, end that now, so no more requests go to its driver. Then
    // release what a driver that never called DeviceStop left prepared.
    usched_mtx_lock(&entry->Bus->Lock);
    PlatformControllerEndLocked(entry);
    PlatformPreparationEndLocked(entry);
    usched_mtx_unlock(&entry->Bus->Lock);

    // Saved IDs and I/O handles stay with the bus until PlatformBusDestroy succeeds.
    atomic_fetch_sub(&entry->Bus->References, 1);
}

static oserr_t
__PlatformResources(
    _InOut_ struct PlatformEntry*   entry,
    _Out_   struct DeviceResources* resources)
{
    const struct PlatformRegister* range;
    oserr_t                        status;

    // A previous request may have created some or all of the memory handles.
    // Skip those ranges so repeated requests use the same handles, including
    // when an earlier request failed partway through.
    for (unsigned int i = 0; i < entry->Firmware.RegisterCount; i++) {
        if (entry->Resources.Registers[i].Id != UUID_INVALID) {
            continue;
        }

        range = &entry->Firmware.Registers[i];
        status = DmIoCreateMemory(
            &entry->Resources.Registers[i],
            range->Base,
            range->Length
        );
        if (status != OS_EOK) {
            ERROR("__PlatformResources: node %u register %u memory creation failed (%u)",
                  entry->Firmware.FirmwareNode, i, status);
            // Keep earlier handles in the inventory for retry or cleanup.
            return status;
        }
    }

    // All ranges must have handles before the resource list is returned.
    entry->Resources.Count = entry->Firmware.RegisterCount;
    *resources = entry->Resources;
    return OS_EOK;
}

static oserr_t
__PlatformFirmwareNode(
    _In_    struct PlatformEntry* entry,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    struct DeviceFirmwareNodeRequest* request = buffer;
    oserr_t                           status;

    if (buffer == NULL || length != sizeof(struct DeviceFirmwareNodeRequest)) {
        ERROR("__PlatformFirmwareNode: node %u has invalid buffer %p length %zu (%u)",
              entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (request->Reserved != 0) {
        ERROR("__PlatformFirmwareNode: node %u request has reserved value 0x%x (%u)",
              entry->Firmware.FirmwareNode, request->Reserved, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // The answer goes back in the same buffer. Clear what the driver sent,
    // so bytes past the copied window are zero.
    memset(&request->Data[0], 0, sizeof(request->Data));
    status = FdtNodeDescriptionRead(
        entry->Bus->Tree,
        entry->Firmware.FirmwareNode,
        request->Offset,
        &request->Data[0],
        sizeof(request->Data),
        &request->Length,
        &request->Count
    );
    if (status != OS_EOK) {
        ERROR("__PlatformFirmwareNode: node %u description at offset %u could not be read (%u)",
              entry->Firmware.FirmwareNode, request->Offset, status);
    }
    return status;
}

static oserr_t
__PlatformControl(
    _In_    void*               context,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    struct PlatformEntry* entry = context;
    struct PlatformBus*   bus = entry->Bus;
    oserr_t               status;

    // Hold the bus lock while reading or changing saved device state. Requests
    // must be serialized with each other and with publication and removal.
    // Check each request's buffer size before reading its contents.
    usched_mtx_lock(&bus->Lock);
    if (bus->State == PlatformBusRemoving) {
        TRACE("__PlatformControl: node %u bus %u request %u rejected during removal",
              entry->Firmware.FirmwareNode, bus->DeviceId, request);
        status = OS_EBUSY;
    } else if (request == OSIOCTLREQUEST_DEVICE_RESOURCES) {
        if (buffer == NULL || length != sizeof(struct DeviceResources)) {
            ERROR("__PlatformControl: node %u has invalid resources buffer %p length %zu (%u)",
                  entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
            status = OS_EINVALPARAMS;
        } else {
            status = __PlatformResources(entry, buffer);
        }
    } else if (request == OSIOCTLREQUEST_ETHERNET_CONFIG) {
        // Reading the firmware configuration does not change hardware.
        // Drivers can query the wiring before preparing the device.
        if (buffer == NULL || length != sizeof(struct DeviceEthernetConfiguration)) {
            status = OS_EINVALPARAMS;
        } else {
            status = FdtEthernetConfiguration(
                bus->Tree,
                entry->Firmware.FirmwareNode,
                buffer
            );
        }
    } else if (request == OSIOCTLREQUEST_FIRMWARE_NODE) {
        // Like the Ethernet configuration, this reads firmware data only.
        status = __PlatformFirmwareNode(entry, buffer, length);
    } else if (request == OSIOCTLREQUEST_SUPPLY_CONTROL) {
        status = PlatformSupplyControl(entry, principal, buffer, length);
    } else if (request == OSIOCTLREQUEST_CLOCK_RATE) {
        status = PlatformClockRate(entry, principal, buffer, length);
    } else if (request == OSIOCTLREQUEST_ETHERNET_PHY_RESET) {
        status = PlatformEthernetReset(entry, principal, buffer, length);
    } else if (request == OSIOCTLREQUEST_DEVICE_SET_STAGE) {
        if (buffer == NULL || length != sizeof(enum DeviceStage)) {
            ERROR("__PlatformControl: node %u has invalid stage buffer %p length %zu (%u)",
                  entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
            status = OS_EINVALPARAMS;
        } else {
            status = PlatformDeviceSetStage(
                entry,
                principal,
                *(enum DeviceStage*)buffer
            );
        }
    } else if (request == OSIOCTLREQUEST_INTERRUPT_QUERY) {
        status = PlatformInterruptQuery(entry, buffer, length);
    } else if (request == OSIOCTLREQUEST_INTERRUPT_CONTROL) {
        status = PlatformInterruptControl(entry, principal, buffer, length);
    } else if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE ||
               request == OSIOCTLREQUEST_CONTROLLER_DISABLE) {
        status = PlatformControllerControl(entry, principal, request, buffer, length);
    } else {
        TRACE("__PlatformControl: node %u request %u is not supported",
              entry->Firmware.FirmwareNode, request);
        status = OS_ENOTSUPPORTED;
    }

    // Preparing or stopping a device may have ended a controller whose driver
    // stopped answering. Free such records once their last user is gone.
    PlatformControllerCollectLocked(bus);
    usched_mtx_unlock(&bus->Lock);
    return status;
}

static const DmDeviceBusOperations_t g_platformOperations = {
    .DescribeDma = PlatformDescribeDma,
    .PrepareDma = PlatformPrepareDma,
    .ReleaseDma = PlatformReleaseDma,
    .AddReference = __PlatformAddReference,
    .Release = __PlatformRelease,
    .Control = __PlatformControl
};

oserr_t
PlatformBusCreate(
    _In_  struct FdtTree*      tree,
    _Out_ struct PlatformBus** busOut)
{
    struct PlatformBus* bus;
    oserr_t             status;

    if (tree == NULL || busOut == NULL) {
        ERROR("PlatformBusCreate: invalid tree %p or output %p (%u)",
              tree, busOut, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }
    
    *busOut = NULL;
    
    bus = calloc(1, sizeof(struct PlatformBus));
    if (bus == NULL) {
        ERROR("PlatformBusCreate: bus allocation failed (%u)", OS_EOOM);
        return OS_EOOM;
    }

    atomic_init(&bus->References, 0);
    usched_mtx_init(&bus->Lock, USCHED_MUTEX_PLAIN);
    FdtTreeAddReference(tree);
    bus->Tree = tree;
    
    status = PlatformCollectDevices(bus, tree);
    if (status != OS_EOK) {
        ERROR("PlatformBusCreate: tree %p device collection failed (%u)", tree, status);
        // Collection runs before publication or I/O handle creation, so the
        // partially built device list can be destroyed here.
        PlatformBusDestroy(bus);
        return status;
    }

    // Regulators must have owners before publication decides which devices
    // wait. Unsupported regulators are logged and skipped. Only a failed
    // allocation stops the bus.
    status = PlatformRegulatorsRegister(bus);
    if (status != OS_EOK) {
        ERROR("PlatformBusCreate: tree %p regulator registration failed (%u)", tree, status);
        PlatformBusDestroy(bus);
        return status;
    }
    
    *busOut = bus;
    return OS_EOK;
}

static oserr_t
__PublishRoot(
    _InOut_ struct PlatformBus* bus)
{
    DmDeviceRegistration_t registration = { .Kind = DmDeviceDescriptionGeneric };
    Device_t*                   device;
    oserr_t                     status;

    device = calloc(1, sizeof(Device_t));
    if (device == NULL) {
        ERROR("__PublishRoot: bus %u device allocation failed (%u)",
              bus->DeviceId, OS_EOOM);
        return OS_EOOM;
    }

    device->Length = sizeof(Device_t);
    device->Identification.Description = strdup("Device Tree platform");
    if (device->Identification.Description == NULL) {
        ERROR("__PublishRoot: bus %u description allocation failed (%u)",
              bus->DeviceId, OS_EOOM);
        free(device);
        return OS_EOOM;
    }
    registration.Description = device;
    
    status = DmPublicationAdd(&bus->Publication, &registration, 0, &bus->DeviceId);
    if (status != OS_EOK) {
        ERROR("__PublishRoot: bus %u root publication failed (%u)", bus->DeviceId, status);
        free(device->Identification.Description);
        free(device);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__PublishEntry(
    _InOut_ struct PlatformBus*   bus,
    _InOut_ struct PlatformEntry* entry)
{
    DmDeviceRegistration_t registration = { .Kind = DmDeviceDescriptionPlatform };
    struct PlatformEntry*  parent;
    PlatformDevice_t*      device;
    uuid_t                 parentId = bus->DeviceId;
    int                    waiting = 0;
    oserr_t                status;

    // The parent must be published before its saved node offset can be resolved
    // to a device-manager ID. Firmware parsing does not assign these IDs.
    if (entry->ParentNode != UINT32_MAX) {
        for (parent = bus->Entries; parent != NULL; parent = parent->Next) {
            if (parent->Firmware.FirmwareNode == entry->ParentNode) {
                break;
            }
        }

        if (parent == NULL || parent->DeviceId == UUID_INVALID) {
            ERROR("__PublishEntry: node %u parent node %u is missing or unpublished (%u)",
                  entry->Firmware.FirmwareNode, entry->ParentNode, OS_EINVALPARAMS);
            return OS_EINVALPARAMS;
        }
        
        parentId = parent->DeviceId;
    }

    device = malloc(sizeof(PlatformDevice_t));
    if (device == NULL) {
        ERROR("__PublishEntry: node %u device allocation failed (%u)",
              entry->Firmware.FirmwareNode, OS_EOOM);
        return OS_EOOM;
    }

    // Publication needs a separate record and name. The inventory remains
    // available for resource requests and cleanup after this record is removed.
    *device = entry->Firmware;
    
    device->Base.ParentId = parentId;
    device->Base.Identification.Description = strdup(entry->Firmware.Base.Identification.Description);
    if (device->Base.Identification.Description == NULL) {
        ERROR("__PublishEntry: node %u description allocation failed (%u)",
              entry->Firmware.FirmwareNode, OS_EOOM);
        free(device);
        return OS_EOOM;
    }
    
    registration.Description = &device->Base;
    if (!entry->IsBus) {
        registration.Bus.Operations = &g_platformOperations;
        registration.Bus.Context = entry;

        // A device whose dependencies lack an owner is published, but not given
        // to a driver yet. Decide and mark it under the lock, so an owner that
        // registers from now on sees the mark and releases it.
        usched_mtx_lock(&bus->Lock);
        entry->Binding = PlatformBindingAllowed;
        if (PlatformWaitingCheckLocked(entry, PlatformWaitingLogTrace)) {
            entry->Binding = PlatformBindingWaiting;
        }
        waiting = entry->Binding == PlatformBindingWaiting;
        usched_mtx_unlock(&bus->Lock);
    }
    
    status = DmPublicationAdd(
        &bus->Publication,
        &registration,
        !entry->IsBus && !waiting,
        &entry->DeviceId
    );
    if (status != OS_EOK) {
        ERROR("__PublishEntry: node %u parent device %u publication failed (%u)",
              entry->Firmware.FirmwareNode, parentId, status);
        free(device->Base.Identification.Description);
        free(device);
        return status;
    }

    // An owner registered between the check and the publication. Its release
    // skipped this device, which had no ID yet, so enable binding here. The
    // group enables it with the rest of the bus.
    if (waiting) {
        usched_mtx_lock(&bus->Lock);
        waiting = entry->Binding == PlatformBindingWaiting;
        usched_mtx_unlock(&bus->Lock);
        if (!waiting) {
            status = DmPublicationAllowBinding(&bus->Publication, entry->DeviceId);
            if (status != OS_EOK) {
                ERROR("__PublishEntry: node %u could not be marked for binding (%u)",
                      entry->Firmware.FirmwareNode, status);
                return status;
            }
        }
    }
    return OS_EOK;
}

oserr_t
PlatformBusPublish(
    _InOut_ struct PlatformBus* bus)
{
    struct PlatformEntry* entry;
    oserr_t               status;
    oserr_t               cleanup;

    if (bus->State == PlatformBusRemoving) {
        TRACE("PlatformBusPublish: bus %u is being removed", bus->DeviceId);
        return OS_EBUSY;
    }
    
    // Finish a previous failed rollback before adding records again. Its saved
    // IDs may still refer to entries that the device manager has not removed.
    if (bus->Publication.State == DmPublicationRemoving) {
        status = DmPublicationRemove(&bus->Publication);
        if (status != OS_EOK) {
            ERROR("PlatformBusPublish: bus %u pending publication removal failed (%u)",
                  bus->DeviceId, status);
            return status;
        }
    }

    if (bus->Publication.State == DmPublicationCollecting) {
        status = __PublishRoot(bus);
        if (status != OS_EOK) {
            goto rollback;
        }
        
        for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
            status = __PublishEntry(bus, entry);
            if (status != OS_EOK) {
                goto rollback;
            }
        }
        
        status = DmPublicationFinish(&bus->Publication);
        if (status != OS_EOK) {
            ERROR("PlatformBusPublish: bus %u publication finish failed (%u)",
                  bus->DeviceId, status);
            goto rollback;
        }
    }

    status = DmPublicationPrepareDma(&bus->Publication);
    if (status != OS_EOK) {
        ERROR("PlatformBusPublish: bus %u DMA publication failed: %u", bus->DeviceId, status);
        return status;
    }

    // Drivers may request resources as soon as binding begins. Publish the
    // complete parent/child inventory before allowing any of them to start.
    status = DmPublicationEnableBinding(&bus->Publication);
    if (status != OS_EOK) {
        ERROR("PlatformBusPublish: bus %u binding enable failed (%u)",
              bus->DeviceId, status);
        return status;
    }
    return OS_EOK;

rollback:
    cleanup = DmPublicationRemove(&bus->Publication);
    if (cleanup != OS_EOK) {
        ERROR("PlatformBusPublish: bus %u rollback kept inventory (%u)",
              bus->DeviceId, cleanup);
    }
    return status;
}

oserr_t
PlatformBusDestroy(
    _In_ struct PlatformBus* bus)
{
    struct PlatformEntry* entry;
    struct PlatformEntry* next;
    oserr_t               status;

    if (bus == NULL) {
        return OS_EOK;
    }

    usched_mtx_lock(&bus->Lock);

    // Devices that work as GPIO or clock controllers registered owners of
    // their own. End those first. A controller still in use keeps the bus.
    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        PlatformControllerEndLocked(entry);
        if (entry->Controller != NULL) {
            TRACE("PlatformBusDestroy: bus %u node %u controller is still in use",
                  bus->DeviceId, entry->Firmware.FirmwareNode);
            usched_mtx_unlock(&bus->Lock);
            return OS_EBUSY;
        }
    }
    
    // Registered dependencies and prepared devices can still use shared hardware
    // when no registry request is running. Clients must release interrupts and
    // stop their devices first. Keep requests available after OS_EBUSY so clients
    // can finish that cleanup.
    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        if (PlatformIsRuntimeBusy(entry)) {
            TRACE("PlatformBusDestroy: bus %u node %u still has active runtime state",
                  bus->DeviceId, entry->Firmware.FirmwareNode);
            usched_mtx_unlock(&bus->Lock);
            return OS_EBUSY;
        }
    }

    // The bus registered the regulator owners itself. Remove them once no
    // device holds a regulator, then check for owners registered by others.
    status = PlatformRegulatorsRemoveLocked(bus);
    if (status != OS_EOK) {
        TRACE("PlatformBusDestroy: bus %u regulators are still in use (%u)", bus->DeviceId, status);
        usched_mtx_unlock(&bus->Lock);
        return status;
    }

    if (bus->Owners != NULL) {
        TRACE("PlatformBusDestroy: bus %u still has registered dependencies", bus->DeviceId);
        usched_mtx_unlock(&bus->Lock);
        return OS_EBUSY;
    }
    bus->State = PlatformBusRemoving;
    usched_mtx_unlock(&bus->Lock);
    
    status = DmPublicationRemove(&bus->Publication);
    if (status != OS_EOK) {
        ERROR("PlatformBusDestroy: bus %u publication removal failed (%u)",
              bus->DeviceId, status);
        return status;
    }
    
    if (atomic_load(&bus->References) != 0) {
        TRACE("PlatformBusDestroy: bus %u still has device references", bus->DeviceId);
        return OS_EBUSY;
    }
    
    // Destroy all I/O handles before freeing any entry. If destruction fails,
    // the remaining inventory and its handles must stay available for retry.
    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        status = DmIoDestroy(entry->Resources.Registers, entry->Firmware.RegisterCount);
        if (status != OS_EOK) {
            ERROR("PlatformBusDestroy: bus %u node %u register handle destruction failed (%u)",
                  bus->DeviceId, entry->Firmware.FirmwareNode, status);
            return status;
        }
    }

    for (entry = bus->Entries; entry != NULL; entry = next) {
        next = entry->Next;
        PlatformPlanFree(entry);
        free(entry->Firmware.Base.Identification.Description);
        free(entry);
    }
    
    FdtTreeRelease(bus->Tree);
    free(bus);
    return OS_EOK;
}
