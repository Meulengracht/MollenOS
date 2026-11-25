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
 * The life of the platform bus: PlatformBusCreate collects its devices from the
 * firmware tree, PlatformBusPublish registers them with the device manager, and
 * PlatformBusDestroy removes them again. The requests for one device are in
 * device.c.
 */

#include <ddk/utils.h>
#include <core/io.h>
#include <stdlib.h>
#include <string.h>

#include "private.h"
#include "collect.h"
#include "controller.h"
#include "device.h"
#include "plan.h"
#include "prepare.h"
#include "regulator.h"
#include "waiting.h"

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
        registration.Bus.Operations = &g_platformDeviceOperations;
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
