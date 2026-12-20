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
 * requests/device.c.
 */

#include <ddk/utils.h>
#include <core/io.h>
#include <stdlib.h>
#include <string.h>

#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>
#include <dependency/owners/regulator.h>

#include <bus/platform/records.h>
#include <bus/platform/lifecycle/collect.h>
#include <bus/platform/requests/device.h>
#include <bus/platform/requests/prepare.h>
#include <bus/platform/owners/dvp.h>
#include <bus/platform/owners/pins.h>
#include <bus/platform/owners/pm.h>
#include <bus/platform/lifecycle/waiting.h>

oserr_t
PlatformBusCreate(
    _In_  struct FdtTree*      tree,
    _Out_ struct PlatformBus** busOut)
{
    struct PlatformBus* bus;
    oserr_t             status;
    oserr_t             cleanup;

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
        cleanup = PlatformBusDestroy(bus);
        if (cleanup != OS_EOK) {
            ERROR("PlatformBusCreate: tree %p partial bus could not be destroyed and is leaked (%u)",
                  tree, cleanup);
        }
        return status;
    }

    // Regulators must have owners before publication decides which devices
    // wait. Unsupported regulators are logged and skipped. Only a failed
    // allocation stops the bus.
    status = DmRegulatorsRegister(bus->Tree, &bus->Regulators);
    if (status != OS_EOK) {
        ERROR("PlatformBusCreate: tree %p regulator registration failed (%u)", tree, status);
        cleanup = PlatformBusDestroy(bus);
        if (cleanup != OS_EOK) {
            ERROR("PlatformBusCreate: tree %p partial bus could not be destroyed and is leaked (%u)",
                  tree, cleanup);
        }
        return status;
    }

    // Pin states that the firmware has set up get their owner here too, for
    // the same reason. Only a failed allocation stops the bus.
    status = PlatformPinControllersRegister(bus);
    if (status != OS_EOK) {
        ERROR("PlatformBusCreate: tree %p pin controller registration failed (%u)", tree, status);
        cleanup = PlatformBusDestroy(bus);
        if (cleanup != OS_EOK) {
            ERROR("PlatformBusCreate: tree %p partial bus could not be destroyed and is leaked (%u)",
                  tree, cleanup);
        }
        return status;
    }

    // The V3D power domain and reset of the pm nodes get their owner here
    // too, for the same reason. Registration only reads the tree. Only a
    // failed allocation stops the bus.
    status = PlatformPowerManagersRegister(bus);
    if (status != OS_EOK) {
        ERROR("PlatformBusCreate: tree %p power manager registration failed (%u)", tree, status);
        cleanup = PlatformBusDestroy(bus);
        if (cleanup != OS_EOK) {
            ERROR("PlatformBusCreate: tree %p partial bus could not be destroyed and is leaked (%u)",
                  tree, cleanup);
        }
        return status;
    }

    // The HDMI resets and clock gates of the dvp nodes get their owner here
    // too, for the same reason. Registration only reads the tree. Only a
    // failed allocation stops the bus.
    status = PlatformDvpBlocksRegister(bus);
    if (status != OS_EOK) {
        ERROR("PlatformBusCreate: tree %p dvp block registration failed (%u)", tree, status);
        cleanup = PlatformBusDestroy(bus);
        if (cleanup != OS_EOK) {
            ERROR("PlatformBusCreate: tree %p partial bus could not be destroyed and is leaked (%u)",
                  tree, cleanup);
        }
        return status;
    }
    
    DmWaitingRegisterBus(&bus->WaitingListener, PlatformWaitingReleaseCallback, bus);

    *busOut = bus;
    return OS_EOK;
}

static oserr_t
__PublishRoot(
    _InOut_ struct PlatformBus* bus)
{
    DmDeviceRegistration_t registration = { .Kind = DmDeviceDescriptionGeneric };
    Device_t               root = { .Length = sizeof(Device_t) };
    oserr_t                status;

    registration.Description = &root;
    status = DmPublicationAddCopy(&bus->Publication, &registration, "Device Tree platform", 0, &bus->DeviceId);
    if (status != OS_EOK) {
        ERROR("__PublishRoot: bus %u root publication failed (%u)", bus->DeviceId, status);
        return status;
    }
    return OS_EOK;
}

// Finds the device-manager ID of the entry's parent. Entries without a
// parent node keep the bus ID that parentId holds on entry. The parent must
// be published already.
static oserr_t
__PublishParentId(
    _In_    struct PlatformBus*         bus,
    _In_    const struct PlatformEntry* entry,
    _InOut_ uuid_t*                     parentId)
{
    struct PlatformEntry* parent;

    // The parent must be published before its saved node offset can be resolved
    // to a device-manager ID. Firmware parsing does not assign these IDs.
    if (entry->ParentNode == UINT32_MAX) {
        return OS_EOK;
    }

    for (parent = bus->Entries; parent != NULL; parent = parent->Next) {
        if (parent->Firmware.FirmwareNode == entry->ParentNode) {
            break;
        }
    }

    if (parent == NULL || parent->DeviceId == UUID_INVALID) {
        ERROR("__PublishParentId: node %u parent node %u is missing or unpublished (%u)",
              entry->Firmware.FirmwareNode, entry->ParentNode, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }
    
    *parentId = parent->DeviceId;
    return OS_EOK;
}

// Decides under the bus lock whether the device waits for a dependency
// owner before it goes to a driver, and marks it. Returns 1 when it waits.
static int
__PublishMarkWaiting(
    _In_    struct PlatformBus*   bus,
    _InOut_ struct PlatformEntry* entry)
{
    int waiting;

    // A device whose dependencies lack an owner is published, but not given
    // to a driver yet. Decide and mark it under the lock, so an owner that
    // registers from now on sees the mark and releases it.
    usched_mtx_lock(&bus->Lock);
    entry->Binding = PlatformBindingAllowed;

    // The check asks the owners, which the dependency lock protects.
    DmDependencyLock();
    if (DmConsumerWaitingCheck(&entry->Consumer, DmWaitingLogTrace)) {
        entry->Binding = PlatformBindingWaiting;
    }
    DmDependencyUnlock();
    waiting = entry->Binding == PlatformBindingWaiting;
    usched_mtx_unlock(&bus->Lock);
    return waiting;
}

// Enables binding of a waiting device whose owner registered between the
// check and the publication. That owner's release skipped this device,
// which had no ID yet. A device that still waits is left as it is.
static oserr_t
__PublishLateBinding(
    _In_ struct PlatformBus*   bus,
    _In_ struct PlatformEntry* entry)
{
    int     waiting;
    oserr_t status;

    usched_mtx_lock(&bus->Lock);
    waiting = entry->Binding == PlatformBindingWaiting;
    usched_mtx_unlock(&bus->Lock);
    if (!waiting) {
        status = DmPublicationAllowBinding(&bus->Publication, entry->DeviceId);
        if (status != OS_EOK) {
            ERROR("__PublishLateBinding: node %u could not be marked for binding (%u)",
                  entry->Firmware.FirmwareNode, status);
            return status;
        }
    }
    return OS_EOK;
}

// Steps:
// 1. Find the parent's device-manager ID (__PublishParentId).
// 2. Copy the record with that parent and, for a device, decide whether it
//    waits for a dependency owner (__PublishMarkWaiting).
// 3. Publish the copy.
// 4. Enable binding when the owner arrived meanwhile (__PublishLateBinding).
// The waiting mark is set before publication, so an owner that registers
// from then on sees it and releases the device.
static oserr_t
__PublishEntry(
    _InOut_ struct PlatformBus*   bus,
    _InOut_ struct PlatformEntry* entry)
{
    DmDeviceRegistration_t registration = { .Kind = DmDeviceDescriptionPlatform };
    PlatformDevice_t       description;
    uuid_t                 parentId = bus->DeviceId;
    int                    waiting = 0;
    oserr_t                status;

    status = __PublishParentId(bus, entry, &parentId);
    if (status != OS_EOK) {
        return status;
    }

    // The registry gets its own copy of the record and of the name. The
    // inventory remains available for resource requests and cleanup after
    // that copy is removed. Only the parent differs from the saved record.
    description = entry->Firmware;
    description.Base.ParentId = parentId;
    registration.Description = &description.Base;
    if (!entry->IsBus) {
        registration.Bus.Operations = &g_platformDeviceOperations;
        registration.Bus.Context = entry;
        waiting = __PublishMarkWaiting(bus, entry);
    }
    
    status = DmPublicationAddCopy(
        &bus->Publication,
        &registration,
        entry->Firmware.Base.Identification.Description,
        !entry->IsBus && !waiting,
        &entry->DeviceId
    );
    if (status != OS_EOK) {
        ERROR("__PublishEntry: node %u parent device %u publication failed (%u)",
              entry->Firmware.FirmwareNode, parentId, status);
        return status;
    }

    // An owner registered between the check and the publication. The group
    // enables the device with the rest of the bus otherwise.
    if (waiting) {
        return __PublishLateBinding(bus, entry);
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

    // The controllers, the tokens and the owners checked below are shared
    // with the dependency layer, so its lock is held for all of it.
    usched_mtx_lock(&bus->Lock);
    DmDependencyLock();

    // Devices that work as GPIO or clock controllers registered owners of
    // their own. End those first. A controller still in use keeps the bus.
    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        DmControllerEnd(&entry->Consumer);
        if (entry->Consumer.Controller != NULL) {
            TRACE("PlatformBusDestroy: bus %u node %u controller is still in use",
                  bus->DeviceId, entry->Firmware.FirmwareNode);
            DmDependencyUnlock();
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
            DmDependencyUnlock();
            usched_mtx_unlock(&bus->Lock);
            return OS_EBUSY;
        }
    }

    // The bus registered the regulator, pin state, pm and dvp owners itself.
    // Remove them once no device holds one. Only a prepared device holds either, and
    // the check above has already refused those, so neither removal is
    // expected to be busy. The clock owners of the bus's controllers went
    // with their records above. Owners of other buses stay registered.
    status = DmRegulatorsRemove(&bus->Regulators);
    if (status != OS_EOK) {
        TRACE("PlatformBusDestroy: bus %u regulators are still in use (%u)", bus->DeviceId, status);
        DmDependencyUnlock();
        usched_mtx_unlock(&bus->Lock);
        return status;
    }

    status = PlatformPinControllersRemove(bus);
    if (status != OS_EOK) {
        TRACE("PlatformBusDestroy: bus %u pin states are still in use (%u)", bus->DeviceId, status);
        DmDependencyUnlock();
        usched_mtx_unlock(&bus->Lock);
        return status;
    }

    // A pm owner also unmaps its registers here. That can fail, and the
    // owner then stays for the next attempt.
    status = PlatformPowerManagersRemove(bus);
    if (status != OS_EOK) {
        TRACE("PlatformBusDestroy: bus %u power managers could not be removed (%u)", bus->DeviceId, status);
        DmDependencyUnlock();
        usched_mtx_unlock(&bus->Lock);
        return status;
    }

    // A dvp owner unmaps its registers here too, with the same retry.
    status = PlatformDvpBlocksRemove(bus);
    if (status != OS_EOK) {
        TRACE("PlatformBusDestroy: bus %u dvp blocks could not be removed (%u)", bus->DeviceId, status);
        DmDependencyUnlock();
        usched_mtx_unlock(&bus->Lock);
        return status;
    }

    bus->State = PlatformBusRemoving;
    DmDependencyUnlock();
    usched_mtx_unlock(&bus->Lock);
    DmWaitingUnregisterBus(&bus->WaitingListener);
    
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
        DmConsumerPlanFree(&entry->Consumer);
        free(entry->Firmware.Base.Identification.Description);
        free(entry);
    }
    
    FdtTreeRelease(bus->Tree);
    free(bus);
    return OS_EOK;
}
