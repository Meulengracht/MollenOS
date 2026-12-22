/**
 * MollenOS
 *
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

#include <ddk/dma.h>
#include <ddk/utils.h>
#include <internal/_syscalls.h>
#include <os/types/dma.h>
#include <os/types/device.h>
#include <os/usched/mutex.h>
#include <stdlib.h>
#include <string.h>

#include "dma-private.h"
#include "device-private.h"

// A PCI requester ID is 16 bits: bus, device and function number.
#define DM_DMA_REQUESTER_ID_MAX 0xFFFFU

struct usched_mtx g_dmDmaLock;
DmDmaState_t      g_dmDmaState;

// Call with the lifecycle lock held. These lists are limited by the kernel's
// attachment limit. They are only used while publishing and controlling devices,
// never during driver DMA I/O.
static DmDmaAttachment_t*
__FindDmaDevice(
    _In_ uuid_t device)
{
    DmDmaAttachment_t* entry;

    for (entry = g_dmDmaState.Devices; entry != NULL; entry = entry->Next) {
        if (entry->Device == device) {
            return entry;
        }
    }
    return NULL;
}

static DmDmaHost_t*
__FindDmaHost(
    _In_ uuid_t device)
{
    DmDmaHost_t* host;

    for (host = g_dmDmaState.Hosts; host != NULL; host = host->Next) {
        if (host->Device == device) {
            return host;
        }
    }
    return NULL;
}

// Call with g_dmDmaLock held. Takes a device record out of its host record. A
// host record with no devices left is freed, because nothing refers to it any
// more.
static void
__LeaveDmaHost(
    _InOut_ DmDmaAttachment_t* entry)
{
    DmDmaHost_t** hostLink;
    DmDmaHost_t*  host = entry->Host;

    entry->Host = NULL;
    if (host == NULL || --host->Devices != 0) {
        return;
    }

    for (hostLink = &g_dmDmaState.Hosts; *hostLink != host; hostLink = &(*hostLink)->Next) {
    }
    *hostLink = host->Next;
    free(host);
}

// Checks that a saved route holds what its kind needs before the kernel is
// called. Every route needs a host. A direct route needs 1 to DMA_MAX_RANGES
// ranges and a known cache policy. A translated route has no ranges, because
// the kernel picks the device addresses. It must be coherent, because the
// kernel builds every domain as coherent, and its requester ID must fit in
// the 16 bits of a PCI requester ID. Only a translated route carries the
// memory windows of its PCI root.
static bool
__DmaDescriptionIsValid(
    _In_ const DmDmaDescription_t* description)
{
    if (description->HostId == UUID_INVALID) {
        return false;
    }

    switch (description->RouteKind) {
        case DmDmaRouteKindDirect:
            return description->Map.Count != 0 && description->Map.Count <= DMA_MAX_RANGES &&
                description->RootWindowCount == 0 &&
                (description->CachePolicy == DmDmaCacheCoherent ||
                 description->CachePolicy == DmDmaCacheNonCoherent);

        case DmDmaRouteKindTranslated:
            if (description->RequesterKind == DmDmaRequesterDeviceTree) {
                return description->Map.Count == 0 &&
                    description->RootWindowCount == 0 &&
                    description->Segment == 0 &&
                    description->RequesterId != 0 &&
                    description->RequesterId != UINT32_MAX &&
                    (description->CachePolicy == DmDmaCacheCoherent ||
                     description->CachePolicy == DmDmaCacheNonCoherent);
            }
            if (description->RequesterKind != DmDmaRequesterPci) {
                return false;
            }
            return description->Map.Count == 0 &&
                description->RootWindowCount <= DM_DMA_MAX_ROOT_WINDOWS &&
                description->CachePolicy == DmDmaCacheCoherent &&
                description->RequesterId <= DM_DMA_REQUESTER_ID_MAX;

        default:
            return false;
    }
}

// Build the kernel's input from the saved direct route. Unused range entries
// and reserved fields are zeroed on purpose, because the kernel checks them
// when it validates the registration.
static oserr_t
__RegisterDirectAttachment(
    _InOut_ DmDmaAttachment_t* entry)
{
    OSDmaAttachmentParameters_t parameters = { 0 };
    const DmDmaDescription_t*   description = &entry->Description;
    oserr_t                     status;
    uint32_t                    i;

    parameters.Version = DMA_ATTACHMENT_VERSION;
    parameters.Device = entry->Device;
    parameters.Host = description->HostId;
    parameters.RequesterGroup = description->HostId;
    parameters.ResetGroup = description->HostId;
    parameters.AddressLimit = description->AddressLimit;
    parameters.CachePolicy = description->CachePolicy;
    parameters.RangeCount = description->Map.Count;

    for (i = 0; i < parameters.RangeCount; i++) {
        parameters.Ranges[i].PhysicalBase = description->Map.Ranges[i].PhysicalBase;
        parameters.Ranges[i].DeviceBase = description->Map.Ranges[i].DeviceBase;
        parameters.Ranges[i].Length = description->Map.Ranges[i].Length;
    }

    status = DMAAttachmentRegister(
        g_dmDmaState.Manager,
        &parameters,
        &entry->Id
    );
    if (status != OS_EOK) {
        WARNING("__RegisterDmaAttachment: device %u registration failed: %u", entry->Device, status);
    }
    return status;
}

// Tells whether two windows are equal in every field.
static bool
__SameWindow(
    _In_ const struct PciAddressWindow* left,
    _In_ const struct PciAddressWindow* right)
{
    return left->Space == right->Space && left->Attributes == right->Attributes &&
        left->BusBase == right->BusBase && left->PhysicalBase == right->PhysicalBase &&
        left->Length == right->Length;
}

oserr_t
DmDmaGatherDomainWindows(
    _In_    const DmDmaDescription_t* routes,
    _In_    uint32_t                  routeCount,
    _InOut_ OSDmaDomainParameters_t*  parameters)
{
    uint32_t count = 0;
    oserr_t  status = OS_EOK;

    if ((routes == NULL && routeCount != 0) || parameters == NULL || parameters->WindowCount != 0) {
        ERROR("DmDmaGatherDomainWindows: invalid routes %p (%u) or request %p",
              (const void*)routes, routeCount, (void*)parameters);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < routeCount && status == OS_EOK; i++) {
        const DmDmaDescription_t* route = &routes[i];

        if (route->RouteKind != DmDmaRouteKindTranslated || route->RootWindowCount > DM_DMA_MAX_ROOT_WINDOWS) {
            ERROR("DmDmaGatherDomainWindows: route %u of segment %u requester 0x%04x is not translated "
                  "or has %u windows", i, route->Segment, route->RequesterId, route->RootWindowCount);
            status = OS_EINVALPARAMS;
            break;
        }

        for (uint32_t j = 0; j < route->RootWindowCount; j++) {
            const struct PciAddressWindow* window = &route->RootWindows[j];
            bool                           known = false;

            // Requesters below one root carry the same windows, which the
            // kernel refuses to get twice.
            for (uint32_t k = 0; k < count; k++) {
                if (__SameWindow(&parameters->Windows[k], window)) {
                    known = true;
                    break;
                }
            }

            if (known) {
                continue;
            }

            if (count == DMA_DOMAIN_MAX_WINDOWS) {
                WARNING("DmDmaGatherDomainWindows: the PCI roots of the domain have more than %u memory windows",
                        DMA_DOMAIN_MAX_WINDOWS);
                status = OS_ENOTSUPPORTED;
                break;
            }
            parameters->Windows[count++] = *window;
        }
    }

    // A failed list is not passed on in parts, as a missing window would go
    // unnoticed by the kernel.
    if (status != OS_EOK) {
        memset(&parameters->Windows[0], 0, count * sizeof(struct PciAddressWindow));
        return status;
    }

    parameters->WindowCount = count;
    return OS_EOK;
}

// Step 1 of a translated route: create a DMA domain that holds only this
// device and its one requester, with the memory windows of the requester's
// PCI root. The ID is saved in the record at once, so a later retry skips
// this step. Flags and unused entries stay zero, because the kernel refuses
// anything else.
static oserr_t
__CreateDmaDomain(
    _InOut_ DmDmaAttachment_t* entry)
{
    OSDmaDomainParameters_t   parameters = { 0 };
    const DmDmaDescription_t* description = &entry->Description;
    OSDmaDomainId_t           domain = { 0 };
    oserr_t                   status;

    parameters.Version = DMA_ATTACHMENT_VERSION;
    parameters.Host = description->HostId;
    parameters.RequesterCount = 1;
    parameters.DeviceCount = 1;
    parameters.AddressLimit = description->AddressLimit;
    parameters.Requesters[0].Kind = description->RequesterKind == DmDmaRequesterDeviceTree ?
                                    DMA_REQUESTER_DEVICE_TREE : DMA_REQUESTER_PCI;
    parameters.Requesters[0].Segment = description->Segment;
    parameters.Requesters[0].Id = description->RequesterId;
    parameters.Devices[0] = entry->Device;

    // DmDmaGatherDomainWindows logs why it refuses the windows.
    status = DmDmaGatherDomainWindows(description, 1, &parameters);
    if (status != OS_EOK) {
        return status;
    }

    status = DMADomainCreate(
        g_dmDmaState.Manager,
        &parameters,
        &domain
    );
    if (status != OS_EOK) {
        return status;
    }

    entry->DomainId = domain;
    return OS_EOK;
}

// The kernel could not give the device a domain of its own. The device then
// ends up as it would on a root without a DMA answer: its route becomes
// unavailable and it leaves its host record. It is still published, and its
// driver gets OS_ENOTSUPPORTED when it opens DMA.
static void
__DropTranslatedRoute(
    _InOut_ DmDmaAttachment_t* entry,
    _In_    oserr_t            status)
{
    WARNING("__DropTranslatedRoute: device %u gets no DMA, no domain for segment %u requester 0x%04x: %u",
            entry->Device, entry->Description.Segment, entry->Description.RequesterId, status);
    entry->RouteState = DmDmaRouteUnavailable;
    __LeaveDmaHost(entry);
}

// Step 2 of a translated route: register the device into its saved domain.
// ResetGroup stays the host ID, as for a direct route, so stopping a host
// works the same for both kinds. A failure keeps the domain for the next try.
static oserr_t
__RegisterTranslatedAttachment(
    _InOut_ DmDmaAttachment_t* entry)
{
    OSDmaTranslatedAttachmentParameters_t parameters = { 0 };
    const DmDmaDescription_t*             description = &entry->Description;
    oserr_t                               status;

    parameters.Version = DMA_ATTACHMENT_VERSION;
    parameters.Device = entry->Device;
    parameters.Domain = entry->DomainId;
    parameters.ResetGroup = description->HostId;
    parameters.AddressLimit = description->AddressLimit;

    status = DMAAttachmentRegisterTranslated(
        g_dmDmaState.Manager,
        &parameters,
        &entry->Id
    );
    if (status != OS_EOK) {
        WARNING("__RegisterTranslatedAttachment: device %u registration in domain %llu failed: %u",
                entry->Device, (unsigned long long)entry->DomainId.Value, status);
    }
    return status;
}

// Registers a translated route in two steps (B6 in docs/iommu-patch-4b.md).
// Step 1 creates the domain, and only runs while the record has no domain ID.
// Step 2 registers the device into it. When the kernel refuses the domain for
// this device, the device is kept without DMA and OS_EOK is returned, so the
// rest of its group can still be published:
// - OS_ENOTSUPPORTED: the IOMMU unit of the requester did not start, or its
//   route cannot be used.
// - OS_ENOENT: no IOMMU unit translates for the requester.
// - OS_ETIMEOUT: the IOMMU units did not finish starting in time.
// - OS_EBUSY: another domain still reserves the requester, normally one that
//   was left behind by a failed cleanup.
// Any other error means nothing was created, so the next registration tries
// step 1 again.
static oserr_t
__RegisterTranslatedRoute(
    _InOut_ DmDmaAttachment_t* entry)
{
    oserr_t status;

    if (entry->DomainId.Value == 0) {
        status = __CreateDmaDomain(entry);
        switch (status) {
            case OS_EOK:
                break;

            case OS_ENOTSUPPORTED:
            case OS_ENOENT:
            case OS_ETIMEOUT:
            case OS_EBUSY:
                __DropTranslatedRoute(entry, status);
                return OS_EOK;

            default:
                WARNING("__RegisterTranslatedRoute: device %u domain creation failed: %u",
                        entry->Device, status);
                return status;
        }
    }
    return __RegisterTranslatedAttachment(entry);
}

// Call with g_dmDmaLock held. The lock stays held across the kernel calls,
// including a domain creation that waits for the IOMMU unit to start, so no
// record is ever seen halfway through registration.
static oserr_t
__RegisterDmaAttachment(
    _InOut_ DmDmaAttachment_t* entry)
{
    if (!__DmaDescriptionIsValid(&entry->Description)) {
        ERROR("__RegisterDmaAttachment: device %u has an invalid route", entry->Device);
        return OS_EINVALPARAMS;
    }

    if (entry->Description.RouteKind == DmDmaRouteKindTranslated) {
        return __RegisterTranslatedRoute(entry);
    }
    return __RegisterDirectAttachment(entry);
}

oserr_t
DmDmaInitialize(void)
{
    oserr_t status;
    oserr_t cleanup;

    // Startup runs on a single thread, before any device is discovered. Never
    // replace the manager after a failure, because the failed call may already
    // have created state in the kernel.
    if (g_dmDmaState.ManagerState != DmDmaManagerNotStarted) {
        return g_dmDmaState.ManagerState == DmDmaManagerReady ? OS_EOK : OS_ECANCELLED;
    }
    g_dmDmaState.ManagerState = DmDmaManagerUnavailable;

    status = DMAManagerCreate(&g_dmDmaState.Manager);
    if (status != OS_EOK) {
        ERROR("DmDmaInitialize: manager creation failed: %u", status);
        return status;
    }

    // The queued worker may start on another scheduler thread right away. Hold
    // the lifecycle mutex so it waits until queue setup has either finished or
    // failed, and so ManagerState always matches the manager it will see.
    usched_mtx_lock(&g_dmDmaLock);
    g_dmDmaState.ManagerState = DmDmaManagerReady;

    status = DmDmaRecoveryInitialize(g_dmDmaState.Manager);
    if (status != OS_EOK) {
        ERROR("DmDmaInitialize: event subscription failed: %u", status);
        g_dmDmaState.ManagerState = DmDmaManagerUnavailable;
        usched_mtx_unlock(&g_dmDmaLock);

        cleanup = Syscall_HandleDestroy(g_dmDmaState.Manager);
        if (cleanup != OS_EOK && cleanup != OS_EINCOMPLETE && cleanup != OS_ENOENT) {
            ERROR("DmDmaInitialize: manager rollback failed: %u", cleanup);
        } else {
            g_dmDmaState.Manager = UUID_INVALID;
        }
        return status;
    }
    usched_mtx_unlock(&g_dmDmaLock);
    return OS_EOK;
}

oserr_t
DmDmaRegisterDevice(
    _In_ uuid_t device)
{
    DmDmaAttachment_t* entry;
    DmDmaHost_t*       host;
    DmDmaDescription_t description;
    oserr_t            status;

    usched_mtx_lock(&g_dmDmaLock);
    if (g_dmDmaState.ManagerState != DmDmaManagerReady) {
        status = OS_ECANCELLED;
        goto done;
    }

    entry = __FindDmaDevice(device);
    if (entry != NULL) {
        if (entry->RouteState == DmDmaRouteUnavailable || entry->Id.Value != 0) {
            status = OS_EOK;
        } else {
            status = __RegisterDmaAttachment(entry);
        }
        goto done;
    }

    if (g_dmDmaState.DeviceCount == DMA_MANAGER_MAX_ATTACHMENTS) {
        status = OS_EOVERFLOW;
        goto done;
    }

    status = DmDeviceDescribeDma(device, &description);
    if (status != OS_EOK && status != OS_ENOTSUPPORTED) {
        WARNING("DmDmaRegisterDevice: device %u description failed: %u", device, status);
        goto done;
    }

    entry = calloc(1, sizeof(DmDmaAttachment_t));
    if (entry == NULL) {
        ERROR("DmDmaRegisterDevice: device %u record allocation failed", device);
        status = OS_EOOM;
        goto done;
    }

    entry->Device = device;
    entry->RouteState = status == OS_EOK ? DmDmaRouteReady : DmDmaRouteUnavailable;
    if (entry->RouteState == DmDmaRouteReady) {
        entry->Description = description;

        host = __FindDmaHost(description.HostId);
        if (host == NULL) {
            host = calloc(1, sizeof(DmDmaHost_t));
            if (host == NULL) {
                ERROR("DmDmaRegisterDevice: host %u record allocation failed", description.HostId);
                free(entry);
                status = OS_EOOM;
                goto done;
            }

            host->Device = description.HostId;
            host->Next = g_dmDmaState.Hosts;

            g_dmDmaState.Hosts = host;
        }
        host->Devices++;
        entry->Host = host;
    }

    // Save the route before calling the kernel. If registration fails, it is
    // retried using this copy. If the syscall itself fails, the first
    // registration is cancelled.
    entry->Next = g_dmDmaState.Devices;
    g_dmDmaState.Devices = entry;
    g_dmDmaState.DeviceCount++;

    if (entry->RouteState == DmDmaRouteReady) {
        status = __RegisterDmaAttachment(entry);
    } else {
        status = OS_EOK;
    }

done:
    usched_mtx_unlock(&g_dmDmaLock);
    return status;
}

// Destroys the domain of a translated route once its attachment is gone. A
// destroy that fails does not keep the device record. The domain then stays in
// the kernel until reboot, and still reserves the requester ID, so a later
// device with the same requester ID gets no DMA.
static void
__DestroyDmaDomain(
    _In_ DmDmaAttachment_t* entry)
{
    oserr_t status;

    status = DMADomainDestroy(g_dmDmaState.Manager, &entry->DomainId);
    if (status != OS_EOK) {
        ERROR("__DestroyDmaDomain: device %u domain %llu could not be destroyed and stays until reboot: %u",
              entry->Device, (unsigned long long)entry->DomainId.Value, status);
    }
}

oserr_t
DmDmaRemoveDevice(
    _In_ uuid_t device)
{
    DmDmaAttachment_t** link;
    DmDmaAttachment_t*  entry;
    DmDevice_t*         registered;
    oserr_t             status = OS_EOK;

    usched_mtx_lock(&g_dmDmaLock);
    
    usched_mtx_lock(&g_dmDevicesLock);
    registered = DmDeviceFindLocked(device);
    if (registered == NULL || registered->State != DmDeviceRemoving) {
        usched_mtx_unlock(&g_dmDevicesLock);
        status = OS_EBUSY;
        goto done;
    }
    usched_mtx_unlock(&g_dmDevicesLock);
    
    for (link = &g_dmDmaState.Devices; *link != NULL; link = &(*link)->Next) {
        if ((*link)->Device == device) {
            break;
        }
    }
    entry = *link;
    if (entry == NULL) {
        goto done;
    }
    
    if (entry->Id.Value != 0) {
        status = DmDmaDrainEventsLocked();
        if (status != OS_EOK) {
            goto done;
        }
    }

    if (entry->Binding.Lease != NULL) {
        status = OS_EBUSY;
        goto done;
    }

    if (entry->Id.Value != 0) {
        if (g_dmDmaState.ManagerState != DmDmaManagerReady) {
            status = OS_ECANCELLED;
            goto done;
        }
        status = DMAAttachmentRemove(g_dmDmaState.Manager, &entry->Id);
        if (status != OS_EOK) {
            WARNING("DmDmaRemoveDevice: device %u attachment removal failed: %u", device, status);
            goto done;
        }
    }

    // A translated route can hold a domain without an attachment, when step 2
    // of its registration never succeeded.
    if (entry->DomainId.Value != 0) {
        if (g_dmDmaState.ManagerState != DmDmaManagerReady) {
            status = OS_ECANCELLED;
            goto done;
        }
        __DestroyDmaDomain(entry);
    }

    *link = entry->Next;
    __LeaveDmaHost(entry);
    g_dmDmaState.DeviceCount--;
    free(entry);

done:
    usched_mtx_unlock(&g_dmDmaLock);
    return status;
}

oserr_t
DmDmaForgetDriver(
    _In_ uuid_t   device,
    _In_ uint64_t principal)
{
    DmDmaAttachment_t* entry;
    oserr_t            status;

    usched_mtx_lock(&g_dmDmaLock);

    // The kernel queues the idle event of the binding when the dead process's
    // handle is gone. Reading it here releases the lease through
    // __ReleaseIdleLeases, as the recovery job would within a second.
    entry = __FindDmaDevice(device);
    if (entry != NULL && entry->Binding.Lease != NULL) {
        status = DmDmaDrainEventsLocked();
        if (status != OS_EOK) {
            usched_mtx_unlock(&g_dmDmaLock);
            return status;
        }
    }

    if (entry == NULL) {
        usched_mtx_unlock(&g_dmDmaLock);
        return OS_EOK;
    }

    // A driver that ended with DMA open makes the kernel ask for a stop of
    // the whole host. A host whose bus cannot stop its hardware keeps its bus
    // guards, the lease included, until its devices are removed, so waiting
    // cannot help then.
    if (entry->Binding.Lease != NULL) {
        status = entry->Host != NULL && entry->Host->State == DmDmaHostStopUnsupported ?
            OS_ENOTSUPPORTED : OS_EBUSY;
        usched_mtx_unlock(&g_dmDmaLock);
        return status;
    }

    if (entry->Binding.Principal == principal) {
        entry->Binding.Principal = 0;
        entry->Binding.RequestId = 0;
        entry->Binding.Result = (OSDmaBindingResult_t) { 0 };
        entry->Binding.Idle = false;
    }
    usched_mtx_unlock(&g_dmDmaLock);
    return OS_EOK;
}

oserr_t
DmDmaCheckAssignmentLocked(
    _In_ uuid_t   device,
    _In_ uint64_t principal)
{
    DmDmaAttachment_t* entry = __FindDmaDevice(device);

    if (principal == 0 || (entry != NULL && entry->Binding.Principal != 0 &&
                          entry->Binding.Principal != principal)) {
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

// Call with the lifecycle mutex held. Once the root device is being removed, no
// new bindings or shared startup are allowed, even if the child device has not
// been marked as removing yet.
static bool
__DmaHostCanStart(
    _In_ DmDmaHost_t* host)
{
    DmDevice_t* root;
    bool        ready;

    if (host->State != DmDmaHostReady) {
        return false;
    }

    usched_mtx_lock(&g_dmDevicesLock);
    root = DmDeviceFindLocked(host->Device);
    ready = root != NULL && root->State != DmDeviceRemoving;
    usched_mtx_unlock(&g_dmDevicesLock);
    return ready;
}

oserr_t
DmDmaCheckControlLocked(
    _In_ uuid_t   device,
    _In_ uint64_t principal)
{
    DmDmaAttachment_t*    entry;
    OSDmaBindParameters_t request;
    OSDmaBindingResult_t  result;
    oserr_t               status;

    status = DmDeviceCheckDriver(device, principal);
    if (status != OS_EOK) {
        return status;
    }

    entry = __FindDmaDevice(device);
    if (g_dmDmaState.ManagerState != DmDmaManagerReady || entry == NULL ||
        entry->RouteState == DmDmaRouteUnavailable || entry->Id.Value == 0) {
        return OS_ENOTSUPPORTED;
    }

    if (entry->RouteState == DmDmaRouteChanged || entry->Binding.Lease == NULL) {
        return OS_ECANCELLED;
    }

    if (!__DmaHostCanStart(entry->Host)) {
        return OS_ECANCELLED;
    }

    // A grant number we saved earlier does not prove the driver still has it.
    // Replay the request to ask the kernel, while holding the lock so recovery
    // cannot run at the same time.
    request = (OSDmaBindParameters_t) {
        .Attachment = entry->Id.Value,
        .Principal = principal,
        .RequestId = entry->Binding.RequestId
    };

    status = DMAAttachmentBind(
        g_dmDmaState.Manager,
        &request,
        &result
    );
    if (status != OS_EOK) {
        WARNING("DmDmaCheckControlLocked: device %u binding check failed: %u", device, status);
        return status;
    }

    if (result.Handle != entry->Binding.Result.Handle || result.Generation != entry->Binding.Result.Generation) {
        return OS_ECANCELLED;
    }
    return OS_EOK;
}

static bool
__SameDmaDescription(
    _In_ const DmDmaDescription_t* left,
    _In_ const DmDmaDescription_t* right)
{
    // Compare only the fields that mean something. Padding and unused range
    // slots hold no route information, so they must not make two otherwise
    // identical descriptions look different. A direct route leaves Segment,
    // RequesterId and RootWindowCount at 0, so comparing them always is safe.
    // The domain of a translated route was built with the saved root
    // windows, so a route with other windows is another route.
    if (left->DeviceId != right->DeviceId || left->HostId != right->HostId ||
        left->RouteKind != right->RouteKind ||
        left->RequesterKind != right->RequesterKind ||
        left->Segment != right->Segment || left->RequesterId != right->RequesterId ||
        left->AddressLimit != right->AddressLimit || left->CachePolicy != right->CachePolicy ||
        left->Map.Count != right->Map.Count || left->Map.Count > DM_DMA_MAX_RANGES ||
        left->RootWindowCount != right->RootWindowCount || left->RootWindowCount > DM_DMA_MAX_ROOT_WINDOWS) {
        return false;
    }

    for (uint32_t i = 0; i < left->Map.Count; i++) {
        if (left->Map.Ranges[i].PhysicalBase != right->Map.Ranges[i].PhysicalBase ||
            left->Map.Ranges[i].DeviceBase != right->Map.Ranges[i].DeviceBase ||
            left->Map.Ranges[i].Length != right->Map.Ranges[i].Length) {
            return false;
        }
    }

    for (uint32_t i = 0; i < left->RootWindowCount; i++) {
        if (!__SameWindow(&left->RootWindows[i], &right->RootWindows[i])) {
            return false;
        }
    }
    return true;
}

// Works out the DMA_CONTEXT_* flags (ddk/dma.h) that the driver receives
// together with its binding. A driver must know when an IOMMU translates its
// device addresses. virtio, for example, refuses a device that would treat
// those addresses as physical addresses.
static uint32_t
__DmaBindingFlags(
    _In_ const DmDmaAttachment_t* entry)
{
    if (entry->Description.RouteKind == DmDmaRouteKindTranslated) {
        return DMA_CONTEXT_TRANSLATED;
    }
    return 0;
}

oserr_t
DmDmaBind(
    _In_  uint64_t              principal,
    _In_  uuid_t                device,
    _In_  uint64_t              requestId,
    _Out_ OSDmaBindingResult_t* bindingOut,
    _Out_ uint32_t*             flagsOut)
{
    DmDmaAttachment_t*    entry;
    struct DmDmaLease*    lease = NULL;
    OSDmaBindParameters_t request;
    OSDmaBindingResult_t  result;
    oserr_t               status;

    if (bindingOut == NULL || flagsOut == NULL || requestId == 0) {
        return OS_EINVALPARAMS;
    }

    if (requestId == UINT64_MAX) {
        return OS_EOVERFLOW;
    }

    usched_mtx_lock(&g_dmDmaLock);
    status = DmDeviceCheckDriver(device, principal);
    if (status != OS_EOK) {
        WARNING("DmDmaBind: device %u caller %llu is not assigned: %u",
                device, (unsigned long long)principal, status);
        goto done;
    }

    status = DmDmaDrainEventsLocked();
    if (status != OS_EOK) {
        goto done;
    }

    entry = __FindDmaDevice(device);
    if (entry == NULL || entry->RouteState == DmDmaRouteUnavailable || entry->Id.Value == 0) {
        status = OS_ENOTSUPPORTED;
        goto done;
    }

    if (entry->RouteState == DmDmaRouteChanged || !__DmaHostCanStart(entry->Host)) {
        status = OS_ECANCELLED;
        goto done;
    }

    status = DmDmaCheckAssignmentLocked(device, principal);
    if (status != OS_EOK) {
        goto done;
    }

    if (requestId < entry->Binding.RequestId ||
        (requestId == entry->Binding.RequestId && entry->Binding.Lease == NULL)) {
        status = OS_ECANCELLED;
        goto done;
    }

    if (entry->Binding.Lease != NULL && requestId != entry->Binding.RequestId) {
        status = OS_EBUSY;
        goto done;
    }

    request = (OSDmaBindParameters_t) {
        .Attachment = entry->Id.Value,
        .Principal = principal,
        .RequestId = requestId
    };

    if (entry->Binding.Lease == NULL) {
        status = DmDevicePrepareDmaForPrincipal(
            device,
            principal,
            &lease
        );
        if (status != OS_EOK) {
            WARNING("DmDmaBind: device %u active preparation failed: %u", device, status);
            goto done;
        }

        if (!__SameDmaDescription(&entry->Description, DmDmaLeaseGetDescription(lease))) {
            ERROR("DmDmaBind: device %u route changed after registration", device);
            entry->RouteState = DmDmaRouteChanged;
            DmDmaLeaseRelease(&lease);
            status = OS_ECANCELLED;
            goto done;
        }
    }

    status = DMAAttachmentBind(
        g_dmDmaState.Manager,
        &request,
        &result
    );
    if (status != OS_EOK) {
        WARNING("DmDmaBind: device %u kernel binding failed: %u", device, status);
        DmDmaLeaseRelease(&lease);
        goto done;
    }

    if (lease != NULL) {
        // Save the binding before replying. If the reply fails to send, we
        // cannot know whether the driver got its grant, so the lease is kept
        // until the final idle event arrives.
        entry->Binding.Principal = principal;
        entry->Binding.RequestId = requestId;
        entry->Binding.Lease = lease;
        entry->Binding.Result = result;
        entry->Binding.Idle = false;
    }

    *bindingOut = result;
    *flagsOut = __DmaBindingFlags(entry);

done:
    usched_mtx_unlock(&g_dmDmaLock);
    return status;
}

oserr_t
DmDmaBeginHostStart(
    _In_ uuid_t host)
{
    DmDmaHost_t* entry;
    oserr_t      status;

    usched_mtx_lock(&g_dmDmaLock);
    status = DmDmaDrainEventsLocked();
    if (status != OS_EOK) {
        usched_mtx_unlock(&g_dmDmaLock);
        return status;
    }

    entry = __FindDmaHost(host);
    if (g_dmDmaState.ManagerState != DmDmaManagerReady || entry == NULL || !__DmaHostCanStart(entry)) {
        usched_mtx_unlock(&g_dmDmaLock);
        return OS_ECANCELLED;
    }

    // On success the lock is deliberately left held and passes to the caller
    // that starts the hardware. That caller must call DmDmaEndHostStart after
    // it has released its bus locks.
    return OS_EOK;
}

void
DmDmaEndHostStart(void)
{
    usched_mtx_unlock(&g_dmDmaLock);
}
