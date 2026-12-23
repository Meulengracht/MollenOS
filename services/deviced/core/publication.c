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
 *
 * Registers related devices before allowing their drivers to start.
 */

//#define __TRACE

#include <core/publication.h>
#include <ddk/utils.h>
#include <devices.h>
#include <startup.h>
#include <stdlib.h>
#include <string.h>

#include "dma-private.h"

// How far one entry of a group has come.
enum __DmPublicationEntryState {
    // The description is registered. A new entry starts here, set by
    // DmPublicationAdd.
    __DmPublicationEntryRegistered = 0,
    // The DMA route of the device is registered too.
    __DmPublicationEntryDmaRegistered,
    // The DMA route of the device can never be registered. The device gets no
    // DMA and is not asked again, but a driver may still bind to it.
    __DmPublicationEntryWithoutDma,
    // Driver binding is enabled. Only entries with BindingAllowed get here.
    __DmPublicationEntryBindingEnabled
};

struct __DmPublicationEntry {
    struct __DmPublicationEntry*   Previous;
    struct __DmPublicationEntry*   Next;
    uuid_t*                        DeviceId;
    // The bus allows a driver to bind to this device. This is an option of the
    // entry, not a stage of its life.
    int                            BindingAllowed;
    enum __DmPublicationEntryState State;
};

oserr_t
DmPublicationAdd(
    _InOut_ struct DmPublicationGroup*    group,
    _In_    const DmDeviceRegistration_t* registration,
    _In_    int                           allowBinding,
    _InOut_ uuid_t*                       deviceId)
{
    struct __DmPublicationEntry* entry;
    oserr_t                      status;

    TRACE("DmPublicationAdd(group=%p, state=%i, binding=%i)", group, group->State, allowBinding);

    // Additions require a collecting group and an unused ID location. Once the
    // group is finished, drivers may already be using its devices.
    if (group->State != DmPublicationCollecting || *deviceId != UUID_INVALID) {
        WARNING("DmPublicationAdd: group %p cannot accept device %u in state %i",
                group, *deviceId, group->State);
        return OS_EBUSY;
    }

    // Reserve bookkeeping before transferring the description to the registry.
    // Otherwise an allocation failure could leave an entry we cannot remove.
    entry = calloc(1, sizeof(struct __DmPublicationEntry));
    if (entry == NULL) {
        ERROR("DmPublicationAdd: failed to allocate bookkeeping for group %p", group);
        return OS_EOOM;
    }

    status = DmDeviceCreateWithBus(registration, 0, deviceId);
    if (status != OS_EOK) {
        WARNING("DmPublicationAdd: device registration for group %p failed: %u", group, status);
        // Failed registration leaves the description with the caller.
        free(entry);
        return status;
    }

    entry->DeviceId = deviceId;
    entry->BindingAllowed = allowBinding;
    entry->State = __DmPublicationEntryRegistered;
    entry->Previous = group->Last;

    // The first entry has no predecessor whose next pointer can be updated.
    if (group->Last == NULL) {
        group->First = entry;
    } else {
        group->Last->Next = entry;
    }
    group->Last = entry;

    TRACE("DmPublicationAdd: registered device %u in group %p", *deviceId, group);
    return OS_EOK;
}

oserr_t
DmPublicationAddCopy(
    _InOut_ struct DmPublicationGroup*    group,
    _In_    const DmDeviceRegistration_t* registration,
    _In_    const char*                   name,
    _In_    int                           allowBinding,
    _InOut_ uuid_t*                       deviceId)
{
    DmDeviceRegistration_t copy = *registration;
    Device_t*              device;
    size_t                 length = registration->Description->Length;
    oserr_t                status;

    if (length < sizeof(Device_t)) {
        ERROR("DmPublicationAddCopy: description of %s has length %zu, at least %zu expected (%u)",
              name, length, sizeof(Device_t), OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    device = malloc(length);
    if (device == NULL) {
        ERROR("DmPublicationAddCopy: failed to allocate the description of %s (%u)", name, OS_EOOM);
        return OS_EOOM;
    }
    memcpy(device, registration->Description, length);

    // The registry frees every identification string of a description it
    // owns. The caller keeps its own strings, so the copy starts with none
    // and gets its own copy of the name.
    memset(&device->Identification, 0, sizeof(device->Identification));
    device->Identification.Description = strdup(name);
    if (device->Identification.Description == NULL) {
        ERROR("DmPublicationAddCopy: failed to copy the name of %s (%u)", name, OS_EOOM);
        free(device);
        return OS_EOOM;
    }

    copy.Description = device;
    status = DmPublicationAdd(group, &copy, allowBinding, deviceId);
    if (status != OS_EOK) {
        // The registry did not take the copies, so they are freed here.
        free(device->Identification.Description);
        free(device);
        return status;
    }
    return OS_EOK;
}

oserr_t
DmPublicationAllowBinding(
    _InOut_ struct DmPublicationGroup* group,
    _In_    uuid_t                     deviceId)
{
    struct __DmPublicationEntry* entry;

    // Only a collecting group can change its plan. Later, binding is enabled
    // with DmDeviceEnableDriverBinding directly.
    if (group->State != DmPublicationCollecting) {
        WARNING("DmPublicationAllowBinding: group %p cannot change device %u in state %i",
                group, deviceId, group->State);
        return OS_EBUSY;
    }

    for (entry = group->First; entry != NULL; entry = entry->Next) {
        if (*entry->DeviceId == deviceId) {
            entry->BindingAllowed = 1;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

oserr_t
DmPublicationFinish(
    _InOut_ struct DmPublicationGroup* group)
{
    TRACE("DmPublicationFinish(group=%p, state=%i)", group, group->State);

    // Finishing must not reopen a group that is binding or being removed.
    if (group->State != DmPublicationCollecting) {
        WARNING("DmPublicationFinish: group %p cannot finish in state %i", group, group->State);
        return OS_EBUSY;
    }
    group->State = DmPublicationReady;
    return OS_EOK;
}

// Tells whether a failed DMA registration would fail in the same way on every
// later attempt. These are the errors that also end the startup of a bus.
static int
__DmaFailureIsPermanent(
    _In_ oserr_t status)
{
    DmStartupResult_t result;

    __DmStartupFromStatus(status, &result);
    return result.Outcome == DmStartupFailed;
}

oserr_t
DmPublicationPrepareDma(
    _InOut_ struct DmPublicationGroup* group)
{
    struct __DmPublicationEntry* entry;
    oserr_t                      status;

    if (!DmPublicationIsFinished(group)) {
        return OS_EBUSY;
    }

    // Entries from an earlier attempt keep their registered route, or stay
    // without DMA.
    for (entry = group->First; entry != NULL; entry = entry->Next) {
        if (entry->State != __DmPublicationEntryRegistered) {
            continue;
        }

        status = DmDmaRegisterDevice(*entry->DeviceId);
        if (__DmaFailureIsPermanent(status)) {
            // The fault is in the description of this one device, so the
            // others go on. A bind of its driver gets OS_ENOTSUPPORTED, because
            // the DMA service has no registered route for the device.
            ERROR("DmPublicationPrepareDma: device %u gets no DMA, its route cannot be registered: %u",
                  *entry->DeviceId, status);
            entry->State = __DmPublicationEntryWithoutDma;
            continue;
        }
        if (status != OS_EOK) {
            WARNING("DmPublicationPrepareDma: device %u registration failed: %u", *entry->DeviceId, status);
            return status;
        }
        entry->State = __DmPublicationEntryDmaRegistered;
    }

    group->State = DmPublicationDmaReady;
    return OS_EOK;
}

oserr_t
DmPublicationEnableBinding(
    _InOut_ struct DmPublicationGroup* group)
{
    struct __DmPublicationEntry* entry;
    oserr_t                      status;

    TRACE("DmPublicationEnableBinding(group=%p, state=%i)", group, group->State);

    // Drivers need the complete set, and must never start during removal.
    if (group->State != DmPublicationDmaReady) {
        WARNING("DmPublicationEnableBinding: group %p is not ready in state %i",
                group, group->State);
        return OS_EBUSY;
    }

    for (entry = group->First; entry != NULL; entry = entry->Next) {
        // Skip entries excluded by the bus and successes from earlier attempts.
        if (!entry->BindingAllowed || entry->State == __DmPublicationEntryBindingEnabled) {
            continue;
        }

        status = DmDeviceEnableDriverBinding(*entry->DeviceId);
        if (status != OS_EOK) {
            WARNING("DmPublicationEnableBinding: device %u binding failed: %u; keeping group for retry",
                    *entry->DeviceId, status);
            // Earlier drivers may be running. Keep their entries for removal
            // and retry only entries whose binding is still pending.
            return status;
        }
        entry->State = __DmPublicationEntryBindingEnabled;
        TRACE("DmPublicationEnableBinding: device %u binding enabled", *entry->DeviceId);
    }
    return OS_EOK;
}

oserr_t
DmPublicationRemove(
    _InOut_ struct DmPublicationGroup* group)
{
    struct __DmPublicationEntry* entry;
    oserr_t                      status;

    TRACE("DmPublicationRemove(group=%p, state=%i)", group, group->State);

    group->State = DmPublicationRemoving;

    while (group->Last != NULL) {
        entry = group->Last;

        status = DmDeviceDestroy(*entry->DeviceId);
        if (status != OS_EOK) {
            WARNING("DmPublicationRemove: device %u removal failed: %u; keeping remaining entries",
                    *entry->DeviceId, status);
            // A busy child still needs its parent and bus resources. Keep this
            // entry and all earlier entries until their users have finished.
            return status;
        }

        TRACE("DmPublicationRemove: removed device %u", *entry->DeviceId);
        *entry->DeviceId = UUID_INVALID;

        group->Last = entry->Previous;
        if (group->Last != NULL) {
            // The tail must not point at the entry being freed.
            group->Last->Next = NULL;
        } else {
            group->First = NULL;
        }
        free(entry);
    }

    // Every device has been removed and its saved ID cleared, so the group can
    // be used again.
    group->State = DmPublicationCollecting;
    return OS_EOK;
}
