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
 * A child whose dependencies do not all have an owner yet is published
 * without a driver, see waiting.c.
 *
 */

//#define __TRACE

#include <bus/rp1/bus.h>
#include <bus/rp1/child.h>
#include <bus/rp1/waiting.h>
#include <bus/pci/device.h>
#include <core/publication.h>
#include <ddk/devices/platform.h>
#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/owners.h>
#include <string.h>

// Decides under the bus lock whether the child waits for a dependency owner
// before it goes to a driver, and marks it. Returns 1 when it waits. The mark
// is set before publication, so a controller enable from then on sees it and
// releases the child (waiting.c). A child that waits is named in a NOTICE
// line with the first thing it waits for. On the bundled trees these are
// the children that name a clock or a pin state of the rp1 driver's blocks,
// and they are all released once it has enabled them.
static int
__Rp1PublishMarkWaiting(
    _InOut_ struct Rp1Child* child)
{
    int waiting;

    usched_mtx_lock(&child->Bus->Lock);
    child->Binding = Rp1ChildBindingAllowed;

    // A child waits while a dependency of its plan has no owner. The check
    // asks the owners, which the dependency lock protects.
    DmDependencyLock();
    if (DmConsumerWaitingCheck(&child->Consumer, DmWaitingLogNotice)) {
        child->Binding = Rp1ChildBindingWaiting;
    }
    DmDependencyUnlock();
    waiting = child->Binding == Rp1ChildBindingWaiting;
    usched_mtx_unlock(&child->Bus->Lock);
    return waiting;
}

// Lets the group bind a waiting child whose owner registered between the
// check and the publication. That release skipped this child, which had no
// ID yet. A child that still waits is left as it is.
static oserr_t
__Rp1PublishLateBinding(
    _InOut_ struct DmPublicationGroup* group,
    _In_    struct Rp1Child*           child)
{
    int     waiting;
    oserr_t status;

    usched_mtx_lock(&child->Bus->Lock);
    waiting = child->Binding == Rp1ChildBindingWaiting;
    usched_mtx_unlock(&child->Bus->Lock);
    if (waiting) {
        return OS_EOK;
    }

    status = DmPublicationAllowBinding(group, child->DeviceId);
    if (status != OS_EOK) {
        ERROR("__Rp1PublishLateBinding: node %u could not be marked for binding (%u)",
              child->Firmware.NodeOffset, status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__Rp1PublishChild(
    _InOut_ struct DmPublicationGroup* group,
    _In_    uuid_t                     parentId,
    _InOut_ struct Rp1Child*           child)
{
    DmDeviceRegistration_t     registration = { .Kind = DmDeviceDescriptionPlatform };
    PlatformDevice_t           device = { 0 };
    const struct FdtRp1Device* firmware = &child->Firmware;
    int                        waiting;
    oserr_t                    status;
    unsigned int               i;

    TRACE("__Rp1PublishChild(node=%u)", firmware->NodeOffset);
    
    // The full description must fit in the destination arrays. Reject larger
    // descriptions before copying hardware names, register ranges or interrupts.
    if (firmware->CompatibleLength > PLATFORM_DEVICE_MAX_COMPATIBLES ||
        firmware->RegisterCount > PLATFORM_DEVICE_MAX_REGISTERS ||
        firmware->InterruptCount > PLATFORM_DEVICE_MAX_INTERRUPTS) {
        WARNING("__Rp1PublishChild: node %u exceeds platform resource capacity", firmware->NodeOffset);
        return OS_ENOTSUPPORTED;
    }
    
    // The registry gets its own copy of this record and of the name, so
    // both stay valid after the firmware mapping is released.
    device.Base.Length = sizeof(PlatformDevice_t);
    device.Base.ParentId = parentId;
    device.Version = PLATFORM_DEVICE_VERSION;
    
    // The PCI publication group delays driver binding until hardware setup finishes.
    device.Pending = 0;
    device.FirmwareNode = firmware->NodeOffset;
    device.CompatibleLength = firmware->CompatibleLength;
    memcpy(device.Compatibles, firmware->Compatible, firmware->CompatibleLength);
    device.RegisterCount = firmware->RegisterCount;
    
    for (i = 0; i < firmware->RegisterCount; i++) {
        device.Registers[i].Base = firmware->Registers[i].Base;
        device.Registers[i].Length = firmware->Registers[i].Length;
    }
    
    device.InterruptCount = firmware->InterruptCount;
    for (i = 0; i < firmware->InterruptCount; i++) {
        device.Interrupts[i].Controller = firmware->Interrupts[i].Controller;
        device.Interrupts[i].Number = firmware->Interrupts[i].Number;
        device.Interrupts[i].Type = firmware->Interrupts[i].Type;
    }
    
    // Defer driver binding until the PCI code has added every device record.
    // If an addition fails, the records can be removed before drivers start.
    // A child that waits for an owner is left out of that binding.
    registration.Description = &device.Base;
    registration.Bus.Operations = &g_rp1ChildBusOperations;
    registration.Bus.Context = child;
    waiting = __Rp1PublishMarkWaiting(child);

    status = DmPublicationAddCopy(group, &registration, firmware->Name, !waiting, &child->DeviceId);
    if (status != OS_EOK) {
        ERROR("__Rp1PublishChild: node %u registration failed (%u)",
              firmware->NodeOffset, status);
        return status;
    }
    TRACE("__Rp1PublishChild: node %u described; driver binding deferred", firmware->NodeOffset);

    // A child that waited at the check may have got its last owner before it
    // had an ID. A child that did not wait is bound by the group with the
    // rest of the bus.
    if (waiting) {
        return __Rp1PublishLateBinding(group, child);
    }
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
