/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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

//#define __TRACE

#include <bus/pci/host-private.h>
#include <bus/pci/device.h>
#include <bus/pci/function-handlers.h>
#include <bus/pci/publish.h>
#include <firmware/tree/tree.h>
#include <core/io.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <threads.h>

list_t        g_pciDevices = LIST_INIT;
list_t        g_pciRoots = LIST_INIT;

// Statically initialized, so the lock is usable without a setup step that can fail.
static mtx_t  g_pciDevicesLock = MUTEX_INIT(mtx_plain);
static uuid_t g_nextPciHostId = 1;

static int g_pciInitialized;

void
PciInitialize(
    _In_ const struct PciFunctionHandler* const* handlers,
    _In_ size_t                                handlerCount)
{
    TRACE("PciInitialize()");

    if (g_pciInitialized) {
        return;
    }

    PciFunctionHandlersInitialize(handlers, handlerCount);
    g_pciInitialized = 1;
}

const struct PciHostIdentification*
PciHostGetIdentification(
    _In_ const PciHost_t* host)
{
    return &host->Identification;
}

uuid_t
PciHostGetRootDeviceId(
    _In_ const PciHost_t* host)
{
    if (host->RootDevice == NULL) {
        return UUID_INVALID;
    }
    return host->RootDevice->DeviceId;
}

uuid_t
PciHostGetInterruptControllerId(
    _In_ const PciHost_t* host)
{
    return host->InterruptControllerId;
}

void
PciCriticalSectionEnter(void)
{
    int status;

    status = mtx_lock(&g_pciDevicesLock);
    if (status != thrd_success) {
        ERROR("PciCriticalSectionEnter: failed to lock devices (%u)", status);
    }
}

void
PciCriticalSectionLeave(void)
{
    int status;

    status = mtx_unlock(&g_pciDevicesLock);
    if (status != thrd_success) {
        ERROR("PciCriticalSectionLeave: failed to unlock devices (%u)", status);
    }
}

PciDevice_t*
PciFindDevice(
    _In_ unsigned int segment,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function)
{
    PciDevice_t* device;

    foreach (element, &g_pciDevices) {
        device = element->value;
        if ((unsigned int)device->Host->Identification.Segment != segment) {
            continue;
        }
        if (device->Bus == bus && device->Slot == slot && device->Function == function) {
            return device;
        }
    }
    return NULL;
}

PciHost_t*
PciFindHost(
    _In_ unsigned int segment,
    _In_ unsigned int bus)
{
    PciHost_t* host;

    // A host is listed in g_pciRoots from the end of PciHostRegister until
    // the end of PciHostDestroy, both inside the critical section. A host
    // that teardown has started on, or whose configuration access teardown
    // has already released, is skipped. A failed teardown can leave such a
    // host listed.
    foreach (element, &g_pciRoots) {
        host = ((PciDevice_t*)element->value)->Host;
        if (host->Identification.Segment != segment ||
            bus < host->Identification.BusStart || bus > host->Identification.BusEnd) {
            continue;
        }
        if (host->Status.State == PciHostRemoving || host->Operations == NULL || !host->IoAcquired) {
            return NULL;
        }
        return host;
    }
    return NULL;
}

static oserr_t
__PciDestroyDevice(
    _In_ PciDevice_t* device)
{
    oserr_t status;

    TRACE("__PciDestroyDevice(%u:%u:%u.%u)", device->Host->Identification.Segment,
        device->Bus, device->Slot, device->Function);

    // Remove child devices first. If an attachment is busy, leave that device
    // and its parents allocated. A retry resumes after earlier removals.
    while (device->Children.head != NULL) {
        status = __PciDestroyDevice(device->Children.head->value);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (device->Attachment != NULL) {
        status = device->Handler->Destroy(device->Attachment);
        if (status != OS_EOK) {
            WARNING("__PciDestroyDevice: attachment teardown incomplete for %u:%u:%u.%u (%u)",
                device->Host->Identification.Segment, device->Bus,
                device->Slot, device->Function, status);
            return status;
        }
    }
    
    list_remove(&device->Parent->Children, &device->ChildHeader);
    list_remove(&g_pciDevices, &device->ListHeader);
    free(device->Header);
    free(device);
    return OS_EOK;
}

static int
__PciHasHostBusReferences(
    _In_ PciDevice_t* device)
{
    if (device->HostBusReferences != 0 || device->Msi.Stage != PciMsiUnused || device->Msix != NULL) {
        return 1;
    }
    
    foreach (element, &device->Children) {
        if (__PciHasHostBusReferences(element->value)) {
            return 1;
        }
    }
    return 0;
}

oserr_t
PciHostDestroy(
    _In_ PciHost_t* bus)
{
    oserr_t status;

    TRACE("PciHostDestroy(host=%p)", bus);

    if (bus == NULL) {
        return OS_EOK;
    }
    
    // Callers must stop this host's clients before teardown. Removing device
    // manager entries can cancel pending discovery requests, so the PCI lookup
    // lock must be released while those callbacks run.
    if (bus->RootDevice != NULL && bus->Status.State != PciHostRemoving) {
        status = PciUnpublishDevice(bus->RootDevice);
        if (status != OS_EOK) {
            WARNING("PciHostDestroy: host %u segment %u buses %u-%u remains published (%u)",
                bus->Identification.HostId, bus->Identification.Segment,
                bus->Identification.BusStart, bus->Identification.BusEnd, status);
            return status;
        }
        __PciHostSetState(bus, PciHostRemoving, OS_EOK);
    }

    PciCriticalSectionEnter();
    
    if (bus->RootDevice != NULL) {
        if (__PciHasHostBusReferences(bus->RootDevice)) {
            PciCriticalSectionLeave();
            WARNING("PciHostDestroy: host %u segment %u still has device owners",
                bus->Identification.HostId, bus->Identification.Segment);
            return OS_EBUSY;
        }
        
        while (bus->RootDevice->Children.head != NULL) {
            status = __PciDestroyDevice(bus->RootDevice->Children.head->value);
            if (status != OS_EOK) {
                PciCriticalSectionLeave();
                return status;
            }
        }
    }
    
    if (bus->Operations != NULL && bus->Operations->Destroy != NULL) {
        status = bus->Operations->Destroy(bus);
        if (status != OS_EOK) {
            PciCriticalSectionLeave();
            ERROR("PciHostDestroy: failed to destroy host %u segment %u buses %u-%u (%u)",
                bus->Identification.HostId, bus->Identification.Segment,
                bus->Identification.BusStart, bus->Identification.BusEnd, status);
            return status;
        }
    }
    bus->Operations = NULL;

    status = DmIoRelease(&bus->IoSpace, &bus->IoAcquired);
    if (status != OS_EOK) {
        PciCriticalSectionLeave();
        ERROR("PciHostDestroy: failed to release I/O for host %u segment %u buses %u-%u (%u)",
            bus->Identification.HostId, bus->Identification.Segment,
            bus->Identification.BusStart, bus->Identification.BusEnd, status);
        return status;
    }
    // Keep the host's bus range reserved until all its resources are released.
    if (bus->RootDevice != NULL) {
        list_remove(&g_pciRoots, &bus->RootDevice->ListHeader);
        free(bus->RootDevice);
    }
    FdtTreeRelease(bus->FirmwareTree);
    free(bus->FirmwareSetup);
    free(bus->Resources.Windows);
    free(bus);

    PciCriticalSectionLeave();
    return OS_EOK;
}

oserr_t
PciHostRegister(
    _In_ PciHost_t* host)
{
    PciDevice_t*                        root;
    PciHost_t*                          existing;
    const struct PciHostIdentification* identification;

    TRACE("PciHostRegister(host=%p)", host);

    if (host == NULL) {
        ERROR("PciHostRegister: host is missing");
        return OS_EINVALPARAMS;
    }
    if (host->Operations == NULL) {
        ERROR("PciHostRegister: segment %u buses %u-%u is missing operations",
            host->Identification.Segment, host->Identification.BusStart,
            host->Identification.BusEnd);
        return OS_EINVALPARAMS;
    }
    if (host->Operations->Read == NULL || host->Operations->Write == NULL) {
        ERROR("PciHostRegister: segment %u buses %u-%u is missing configuration access callbacks",
            host->Identification.Segment, host->Identification.BusStart,
            host->Identification.BusEnd);
        return OS_EINVALPARAMS;
    }
    
    identification = &host->Identification;
    if (identification->BusStart > identification->BusEnd) {
        ERROR("PciHostRegister: segment %u has inverted bus range %u-%u",
            identification->Segment, identification->BusStart, identification->BusEnd);
        return OS_EINVALPARAMS;
    }

    PciCriticalSectionEnter();
    if (identification->HostId != UUID_INVALID || host->RootDevice != NULL) {
        PciCriticalSectionLeave();
        WARNING("PciHostRegister: host %u segment %u buses %u-%u is already registered",
            identification->HostId, identification->Segment,
            identification->BusStart, identification->BusEnd);
        return OS_EEXISTS;
    }
    
    foreach (element, &g_pciRoots) {
        existing = ((PciDevice_t*)element->value)->Host;
        if (existing->Identification.Segment != identification->Segment) {
            continue;
        }
        if (identification->BusStart <= existing->Identification.BusEnd &&
            existing->Identification.BusStart <= identification->BusEnd) {
            PciCriticalSectionLeave();
            WARNING("PciHostRegister: segment %u buses %u-%u overlap an existing host",
                identification->Segment, identification->BusStart, identification->BusEnd);
            return OS_EEXISTS;
        }
    }
    
    if (g_nextPciHostId == UUID_INVALID) {
        PciCriticalSectionLeave();
        ERROR("PciHostRegister: host identifiers exhausted for segment %u buses %u-%u",
            identification->Segment, identification->BusStart, identification->BusEnd);
        return OS_EOVERFLOW;
    }

    root = calloc(1, sizeof(PciDevice_t));
    if (root == NULL) {
        PciCriticalSectionLeave();
        ERROR("PciHostRegister: failed to allocate root for segment %u buses %u-%u",
            identification->Segment, identification->BusStart, identification->BusEnd);
        return OS_EOOM;
    }

    // Commit identification only after every operation that can fail. IDs are
    // not reused when a host is removed, including across discovery passes.
    host->Identification.HostId = g_nextPciHostId++;
    
    list_construct(&root->Children);
    ELEMENT_INIT(&root->ListHeader, (uintptr_t)identification->HostId, root);
    root->Host = host;
    root->Bus = identification->BusStart;
    root->IsBridge = 1;
    host->RootDevice = root;
    list_append(&g_pciRoots, &root->ListHeader);
    
    PciCriticalSectionLeave();
    return OS_EOK;
}

oserr_t
PciHostAttach(
    _In_ PciHost_t*      bus,
    _In_ struct FdtTree* tree)
{
    oserr_t status;

    TRACE("PciHostAttach(segment=%u, buses=%u-%u)", bus->Identification.Segment,
        bus->Identification.BusStart, bus->Identification.BusEnd);

    if (bus->Identification.HostId != UUID_INVALID || bus->FirmwareTree != NULL) {
        WARNING("PciHostAttach: host %u segment %u buses %u-%u is already attached",
            bus->Identification.HostId, bus->Identification.Segment,
            bus->Identification.BusStart, bus->Identification.BusEnd);
        return OS_EEXISTS;
    }

    status = PciHostLoadDtWindows(bus);
    if (status != OS_EOK) {
        return status;
    }

    // The constructor uses the common firmware tree without adding a reference.
    // Add a reference for the host before registering it with PCI.
    bus->FirmwareTree = tree;
    if (tree != NULL) {
        FdtTreeAddReference(tree);
    }
    
    status = PciHostRegister(bus);
    if (status != OS_EOK) {
        bus->FirmwareTree = NULL;
        FdtTreeRelease(tree);
        return status;
    }
    return OS_EOK;
}
