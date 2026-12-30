/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * NVMe namespaces: the scan at the end of the bring-up, the format checks,
 * the disk descriptors and the registration with filed. See nvme.h for the
 * interface and docs/nvme-driver-design.md, "Namespaces and disks".
 *
 * Device IDs are unique in the module, from 1 on, so the disks of two
 * controllers never share one. An ID is never given out again.
 */

#define __TRACE
#include <ddk/service/service.h>
#include <os/syslog.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/types/storage.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys_storage_service_client.h>

#include "nvme.h"

extern int __crt_get_server_iod(void);

static uuid_t g_nextDeviceId = 1;

const char*
NvmeNamespaceCheckFormat(
    _In_  const NvmeIdentifyNamespace_t* data,
    _Out_ uint32_t*                      sectorSizeOut)
{
    const NvmeLbaFormat_t* format;
    uint32_t               index = NVME_FLBAS_INDEX(data->FormattedSize);

    if (data->Size == 0) {
        return "its size (NSZE) is 0";
    }

    // NLBAF counts from zero, so index NLBAF is the last format.
    if (index > data->FormatCount || index >= sizeof(data->Formats) / sizeof(data->Formats[0])) {
        return "its LBA format index (FLBAS) names no format";
    }

    format = &data->Formats[index];
    if (format->MetadataSize != 0) {
        return "its LBA format has metadata (MS is not 0)";
    }

    if (data->Protection != 0) {
        return "it uses end-to-end protection (DPS is not 0)";
    }

    if (format->DataShift != 9 && format->DataShift != 12) {
        return "its sector size is not 512 or 4096 bytes";
    }

    *sectorSizeOut = 1U << format->DataShift;
    return NULL;
}

// The storage flags of a namespace's disk. A write protected namespace is a
// read-only disk.
static unsigned int
__DiskFlags(
    _In_ const NvmeIdentifyNamespace_t* data)
{
    unsigned int flags = STORAGE_STATIC;

    if (data->Attributes & NVME_NSATTR_WRITE_PROTECTED) {
        flags |= STORAGE_READONLY;
    }
    return flags;
}

static NvmeNamespace_t*
__CreateNamespace(
    _In_ NvmeController_t*              controller,
    _In_ uint32_t                       namespaceId,
    _In_ const NvmeIdentifyNamespace_t* data,
    _In_ uint32_t                       sectorSize)
{
    NvmeNamespace_t*     ns;
    StorageDescriptor_t* descriptor;

    ns = calloc(1, sizeof(NvmeNamespace_t));
    if (ns == NULL) {
        return NULL;
    }

    ns->Id = namespaceId;
    ns->Registration = NvmeNamespaceNotRegistered;

    // The serial number gets the namespace ID, so two namespaces of one drive
    // get two /storage/<Serial> paths.
    descriptor = &ns->Descriptor;
    descriptor->DeviceID = g_nextDeviceId++;
    descriptor->DriverID = GetNativeHandle(__crt_get_server_iod());
    descriptor->Flags = __DiskFlags(data);
    descriptor->SectorSize = sectorSize;
    descriptor->SectorCount = data->Size;
    descriptor->LUNCount = 1;
    snprintf(descriptor->Model, sizeof(descriptor->Model), "%s", controller->Identity.Model);
    snprintf(descriptor->Serial, sizeof(descriptor->Serial), "%s-n%u", controller->Identity.Serial, namespaceId);
    ELEMENT_INIT(&ns->Header, (void*)(uintptr_t)descriptor->DeviceID, ns);
    return ns;
}

// Moves every namespace of list from to the end of list to.
static void
__MoveNamespaces(
    _In_ list_t* from,
    _In_ list_t* to)
{
    while (from->head != NULL) {
        NvmeNamespace_t* ns = from->head->value;
        list_remove(from, &ns->Header);
        list_append(to, &ns->Header);
    }
}

// The namespace of the previous scan with this NSID, when its size, sector
// size and write protection are still the same. NULL otherwise.
static NvmeNamespace_t*
__FindUnchanged(
    _In_ list_t*                        previous,
    _In_ uint32_t                       namespaceId,
    _In_ const NvmeIdentifyNamespace_t* data,
    _In_ uint32_t                       sectorSize)
{
    foreach (element, previous) {
        NvmeNamespace_t* ns = element->value;

        if (ns->Registration != NvmeNamespaceRemoved && ns->Id == namespaceId &&
            ns->Descriptor.SectorCount == data->Size &&
            ns->Descriptor.SectorSize == sectorSize && ns->Descriptor.Flags == __DiskFlags(data)) {
            return ns;
        }
    }
    return NULL;
}

// Identify Namespace for one active namespace, and a disk for it when the
// driver supports its format. A namespace of the previous scan that has not
// changed is moved over from previous with its disk and device ID.
static oserr_t
__ScanNamespace(
    _In_ NvmeController_t* controller,
    _In_ list_t*           previous,
    _In_ uint32_t          namespaceId)
{
    const NvmeIdentifyNamespace_t* data;
    NvmeNamespace_t*               ns;
    NvmeNamespace_t*               unchanged;
    const char*                    reason;
    uint32_t                       sectorSize = 0;
    oserr_t                        oserr;

    oserr = NvmeAdminIdentify(controller, NVME_IDENTIFY_CNS_NAMESPACE, namespaceId);
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: Identify Namespace for namespace %u failed: %u",
            controller->Device->Base.Id, namespaceId, oserr);
        return oserr;
    }

    data = DMABufferData(controller->IdentifyMemory);
    reason = NvmeNamespaceCheckFormat(data, &sectorSize);
    if (reason != NULL) {
        WARNING("NVMe %u: namespace %u is skipped, as %s", controller->Device->Base.Id, namespaceId, reason);
        return OS_EOK;
    }

    unchanged = __FindUnchanged(previous, namespaceId, data, sectorSize);
    if (unchanged != NULL) {
        list_remove(previous, &unchanged->Header);
        list_append(&controller->Namespaces, &unchanged->Header);
        TRACE("NVMe %u: namespace %u is still disk %u", controller->Device->Base.Id, namespaceId,
            unchanged->Descriptor.DeviceID);
        return OS_EOK;
    }

    ns = __CreateNamespace(controller, namespaceId, data, sectorSize);
    if (ns == NULL) {
        ERROR("NVMe %u: allocating namespace %u failed", controller->Device->Base.Id, namespaceId);
        return OS_EOOM;
    }
    list_append(&controller->Namespaces, &ns->Header);
    NOTICE("NVMe %u: namespace %u is disk %u, \"%s\", %llu sectors of %u bytes%s",
        controller->Device->Base.Id, namespaceId, ns->Descriptor.DeviceID, ns->Descriptor.Serial,
        (unsigned long long)ns->Descriptor.SectorCount, sectorSize,
        (ns->Descriptor.Flags & STORAGE_READONLY) ? ", write protected" : "");
    return OS_EOK;
}

// Unregisters one disk from filed, without waiting for the answer. filed
// unmounts the disk's filesystems, and flushes them first unless reason says
// the disk is gone.
static void
__UnregisterDisk(
    _In_ NvmeController_t*                  controller,
    _In_ NvmeNamespace_t*                   ns,
    _In_ enum sys_storage_unregister_reason reason)
{
    struct vali_link_message message;
    int                      status;

    if (ns->Registration != NvmeNamespaceRegistered) {
        return;
    }

    message = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    ns->Registration = NvmeNamespaceNotRegistered;
    status = sys_storage_unregister(
        GetGrachtClient(),
        &message.base,
        ns->Descriptor.DriverID,
        ns->Descriptor.DeviceID,
        reason
    );
    if (status != 0) {
        ERROR("NVMe %u: unregistering disk %u from filed failed: %i",
            controller->Device->Base.Id, ns->Descriptor.DeviceID, status);
        return;
    }

    status = gracht_client_abandon(GetGrachtClient(), &message.base);
    if (status != 0) {
        WARNING("NVMe %u: dropping the answer of the unregistration of disk %u failed: %i",
            controller->Device->Base.Id, ns->Descriptor.DeviceID, status);
    }
}

// Unregisters the disk of every namespace of the list and frees it. The
// namespaces vanished or changed, so their disks are gone for filed. A
// namespace that a request in flight still uses stays on the controller's
// list as NvmeNamespaceRemoved, and is freed when its last request is
// answered (NvmeNamespaceRelease).
static void
__RemoveNamespaces(
    _In_ NvmeController_t* controller,
    _In_ list_t*           list)
{
    NvmeNamespace_t* ns;

    while (list->head != NULL) {
        ns = list->head->value;
        list_remove(list, &ns->Header);
        if (ns->Registration != NvmeNamespaceRemoved) {
            NOTICE("NVMe %u: namespace %u changed or is gone, disk %u is removed", controller->Device->Base.Id,
                ns->Id, ns->Descriptor.DeviceID);
            __UnregisterDisk(controller, ns, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
        }

        if (NvmeRequestUsesNamespace(controller, ns)) {
            ns->Registration = NvmeNamespaceRemoved;
            list_append(&controller->Namespaces, &ns->Header);
            continue;
        }
        free(ns);
    }
}

// Puts the namespaces back as they were before a scan that failed: the new
// ones are freed, and the old ones go back to the controller.
static void
__RestoreNamespaces(
    _In_ NvmeController_t* controller,
    _In_ list_t*           previous,
    _In_ uuid_t            firstNewDeviceId)
{
    list_t found;

    list_construct(&found);
    __MoveNamespaces(&controller->Namespaces, &found);
    while (found.head != NULL) {
        NvmeNamespace_t* ns = found.head->value;
        list_remove(&found, &ns->Header);
        if (ns->Descriptor.DeviceID >= firstNewDeviceId) {
            free(ns);
        } else {
            list_append(&controller->Namespaces, &ns->Header);
        }
    }
    __MoveNamespaces(previous, &controller->Namespaces);
}

oserr_t
NvmeNamespaceScan(
    _In_ NvmeController_t* controller)
{
    list_t    previous;
    uuid_t    firstNewDeviceId = g_nextDeviceId;
    uint32_t* activeIds;
    uint32_t  i;
    oserr_t   oserr;

    oserr = NvmeAdminIdentify(controller, NVME_IDENTIFY_CNS_ACTIVE_NAMESPACES, 0);
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: reading the active namespace list failed: %u", controller->Device->Base.Id, oserr);
        return oserr;
    }

    // Identify Namespace reuses the Identify buffer, so the list is copied.
    activeIds = malloc(NVME_ACTIVE_NAMESPACE_LIST_LENGTH * sizeof(uint32_t));
    if (activeIds == NULL) {
        ERROR("NVMe %u: allocating the namespace list failed", controller->Device->Base.Id);
        return OS_EOOM;
    }
    memcpy(activeIds, DMABufferData(controller->IdentifyMemory), NVME_ACTIVE_NAMESPACE_LIST_LENGTH * sizeof(uint32_t));

    // The namespaces of an earlier scan (before a reset) are set aside. The
    // scan moves back the ones that did not change.
    list_construct(&previous);
    __MoveNamespaces(&controller->Namespaces, &previous);

    oserr = OS_EOK;
    for (i = 0; i < NVME_ACTIVE_NAMESPACE_LIST_LENGTH && activeIds[i] != 0; i++) {
        oserr = __ScanNamespace(controller, &previous, activeIds[i]);
        if (oserr != OS_EOK) {
            break;
        }
    }
    free(activeIds);
    if (oserr != OS_EOK) {
        __RestoreNamespaces(controller, &previous, firstNewDeviceId);
        return oserr;
    }
    __RemoveNamespaces(controller, &previous);
    if (i == 0) {
        NOTICE("NVMe %u: the controller has no active namespaces", controller->Device->Base.Id);
    }
    return OS_EOK;
}

void
NvmeNamespaceRegisterAll(
    _In_ NvmeController_t* controller)
{
    struct vali_link_message message;
    int                      status;

    foreach (element, &controller->Namespaces) {
        NvmeNamespace_t* ns = element->value;

        if (ns->Registration != NvmeNamespaceNotRegistered) {
            continue;
        }

        // filed asks for the descriptor (stat) at once and starts to read the
        // partition table. The answer of the registration is not awaited: the
        // worker holds the module lock here, and the module main loop, which
        // reads IPC answers, needs the same lock for interrupt events.
        message = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetFile());
        status = sys_storage_register(
            GetGrachtClient(),
            &message.base,
            ns->Descriptor.DriverID,
            ns->Descriptor.DeviceID,
            (enum sys_storage_flags)ns->Descriptor.Flags
        );
        if (status != 0) {
            ERROR("NVMe %u: registering disk %u (namespace %u) with filed failed: %i",
                controller->Device->Base.Id, ns->Descriptor.DeviceID, ns->Id, status);
            continue;
        }
        ns->Registration = NvmeNamespaceRegistered;

        status = gracht_client_abandon(GetGrachtClient(), &message.base);
        if (status != 0) {
            WARNING("NVMe %u: dropping the answer of the registration of disk %u failed: %i",
                controller->Device->Base.Id, ns->Descriptor.DeviceID, status);
        }
    }
}

void
NvmeNamespaceUnregisterAll(
    _In_ NvmeController_t*                  controller,
    _In_ enum sys_storage_unregister_reason reason)
{
    foreach (element, &controller->Namespaces) {
        __UnregisterDisk(controller, element->value, reason);
    }
}

void
NvmeNamespaceRelease(
    _In_ NvmeController_t* controller,
    _In_ NvmeNamespace_t*  ns)
{
    if (ns->Registration != NvmeNamespaceRemoved || NvmeRequestUsesNamespace(controller, ns)) {
        return;
    }
    TRACE("NVMe %u: the last request of removed disk %u is answered", controller->Device->Base.Id,
        ns->Descriptor.DeviceID);
    list_remove(&controller->Namespaces, &ns->Header);
    free(ns);
}

void
NvmeNamespaceFreeAll(
    _In_ NvmeController_t* controller)
{
    NvmeNamespace_t* ns;

    // A disk filed still knows is unregistered first, so filed never asks
    // for a device ID that is gone. The controller is stopped by now, so
    // such a disk cannot be flushed any more.
    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    while (controller->Namespaces.head != NULL) {
        ns = controller->Namespaces.head->value;
        list_remove(&controller->Namespaces, &ns->Header);
        free(ns);
    }
}

NvmeNamespace_t*
NvmeNamespaceFind(
    _In_ NvmeController_t* controller,
    _In_ uuid_t            deviceId)
{
    NvmeNamespace_t* ns = list_find_value(&controller->Namespaces, (void*)(uintptr_t)deviceId);

    // The disk of a removed namespace is gone, also for its own device ID.
    if (ns == NULL || ns->Registration == NvmeNamespaceRemoved) {
        return NULL;
    }
    return ns;
}
