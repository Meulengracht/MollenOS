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
 * SD disk list and the ctt_storage handlers. See disks.h for the rules.
 *
 * The handlers find the adapter by storage device ID and call
 * SDStorageDescribe, SDStorageTransfer or SDStorageFlush, the three adapter
 * calls any job may make. A request for an ID that is unknown, or that
 * belonged to a card that has gone, is answered here with OS_ENOENT and never
 * reaches another card.
 */

#define __TRACE
#include <ctt_storage_service_server.h>
#include <ddk/storage/convert.h>
#include <os/syslog.h>
#include <os/usched/mutex.h>
#include <string.h>

#include <ddk/sd/disks.h>

static list_t            g_disks = LIST_INIT;
static struct usched_mtx g_diskLock;
// Storage device ID of the next disk. The workers of different controllers
// take IDs, so the counter is changed under g_diskLock.
static uuid_t            g_nextStorageId = 1;

void
SDDisksInitialize(void)
{
    usched_mtx_init(&g_diskLock, USCHED_MUTEX_PLAIN);
}

// g_diskLock must be held.
static SDDiskEntry_t*
__FindListedDisk(
    _In_ uuid_t storageId)
{
    return list_find_value(&g_disks, (void*)(uintptr_t)storageId);
}

uuid_t
SDDisksAllocateId(void)
{
    uuid_t storageId;

    usched_mtx_lock(&g_diskLock);
    storageId = g_nextStorageId++;
    usched_mtx_unlock(&g_diskLock);
    return storageId;
}

// Whether a listed disk has this serial. A disk whose description fails is
// not counted. g_diskLock must be held.
static bool
__SerialListed(
    _In_ const char* serial)
{
    StorageDescriptor_t descriptor;
    element_t*          element;

    _foreach(element, &g_disks) {
        SDDiskEntry_t* other = element->value;
        if (SDStorageDescribe(other->Adapter, &descriptor) == OS_EOK &&
            strcmp(descriptor.Serial, serial) == 0) {
            return true;
        }
    }
    return false;
}

// Gives the adapter the first serial that no listed disk has, in the order
// of disks.h. g_diskLock must be held, so no other worker lists a disk with
// the same serial before this one is listed.
static oserr_t
__ChooseSerial(
    _In_ SDStorage_t* adapter,
    _In_ uuid_t       storageId,
    _In_ uuid_t       logId)
{
    static const enum SDStorageSerialSuffix suffixes[] = {
        SDStorageSerialSuffixNone,
        SDStorageSerialSuffixGeneration,
        SDStorageSerialSuffixDeviceId
    };
    StorageDescriptor_t descriptor = { 0 };
    size_t              i;
    oserr_t             oserr;

    for (i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        oserr = SDStorageSetSerialSuffix(adapter, suffixes[i]);
        if (oserr != OS_EOK) {
            return oserr;
        }
        oserr = SDStorageDescribe(adapter, &descriptor);
        if (oserr != OS_EOK) {
            ERROR("SD slot %u: describing storage device %u failed: %u", logId, storageId, oserr);
            return oserr;
        }
        if (!__SerialListed(descriptor.Serial)) {
            if (i != 0) {
                NOTICE("SD slot %u: another disk has the same CID, storage device %u is listed as %s",
                       logId, storageId, descriptor.Serial);
            }
            return OS_EOK;
        }
    }
    ERROR("SD slot %u: every serial of storage device %u is in use, the last tried was %s",
          logId, storageId, descriptor.Serial);
    return OS_EEXISTS;
}

oserr_t
SDDisksAdd(
    _In_ SDDiskEntry_t* entry,
    _In_ SDStorage_t*   adapter,
    _In_ uuid_t         storageId,
    _In_ uuid_t         logId)
{
    oserr_t oserr;

    usched_mtx_lock(&g_diskLock);
    oserr = __ChooseSerial(adapter, storageId, logId);
    if (oserr == OS_EOK) {
        ELEMENT_INIT(&entry->Header, (void*)(uintptr_t)storageId, entry);
        entry->Adapter = adapter;
        entry->LogId = logId;
        list_append(&g_disks, &entry->Header);
    }
    usched_mtx_unlock(&g_diskLock);
    return oserr;
}

bool
SDDisksIsListed(
    _In_ SDDiskEntry_t* entry)
{
    bool listed;

    usched_mtx_lock(&g_diskLock);
    listed = entry->Adapter != NULL;
    usched_mtx_unlock(&g_diskLock);
    return listed;
}

// After this returns, no storage handler uses the adapter any more, because
// the handlers call it only while they hold g_diskLock.
void
SDDisksRemove(
    _In_ SDDiskEntry_t* entry)
{
    uuid_t storageId = (uuid_t)(uintptr_t)entry->Header.key;

    usched_mtx_lock(&g_diskLock);
    list_remove(&g_disks, &entry->Header);
    entry->Adapter = NULL;
    usched_mtx_unlock(&g_diskLock);
    TRACE("SD slot %u: storage device %u is no longer listed", entry->LogId, storageId);
}

void
ctt_storage_stat_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    struct sys_disk_descriptor descriptorOut = { 0 };
    StorageDescriptor_t        descriptor;
    SDDiskEntry_t*             entry;
    oserr_t                    oserr = OS_ENOENT;
    int                        status;

    // deviceId is a storage device ID. One that is unknown or belongs to a
    // card that has gone gets OS_ENOENT.
    usched_mtx_lock(&g_diskLock);
    entry = __FindListedDisk(deviceId);
    if (entry != NULL) {
        oserr = SDStorageDescribe(entry->Adapter, &descriptor);
    }
    usched_mtx_unlock(&g_diskLock);

    // filed asks once when it registers the disk, and the storage layer of
    // each filesystem it mounts asks once more, so every answer is logged.
    // filed itself logs only the serial (in the mount path) and the sector
    // size.
    if (oserr == OS_EOK) {
        NOTICE("SD disks: stat for storage device %u: \"%s\", %llu sectors of %u bytes, flags 0x%x",
            deviceId, descriptor.Model, (unsigned long long)descriptor.SectorCount, descriptor.SectorSize,
            descriptor.Flags);
        to_sys_disk_descriptor_ddk(&descriptor, &descriptorOut);
    } else {
        WARNING("SD disks: stat for storage device %u failed: %u", deviceId, oserr);
    }
    status = ctt_storage_stat_response(message, oserr, &descriptorOut);
    if (status != 0) {
        ERROR("SD disks: sending the stat answer for storage device %u failed: %i", deviceId, status);
    }
}

void
ctt_storage_transfer_invocation(
    _In_ struct gracht_message*            message,
    _In_ const uuid_t                      deviceId,
    _In_ const enum sys_transfer_direction direction,
    _In_ const unsigned int                sectorLow,
    _In_ const unsigned int                sectorHigh,
    _In_ const struct sys_shm_transfer*    buffer,
    _In_ const size_t                      sectorCount)
{
    SDDiskEntry_t* entry;
    uint64_t       firstSector = ((uint64_t)sectorHigh << 32) | sectorLow;
    int            status;

    // SDStorageTransfer never waits, so it runs under g_diskLock. It answers
    // the request itself, now or later from the worker. A request for an
    // unknown or old storage device ID is answered here and never reaches
    // another card.
    usched_mtx_lock(&g_diskLock);
    entry = __FindListedDisk(deviceId);
    if (entry != NULL) {
        SDStorageTransfer(entry->Adapter, message, direction, firstSector, sectorCount, buffer);
    }
    usched_mtx_unlock(&g_diskLock);
    if (entry != NULL) {
        return;
    }

    WARNING("SD disks: transfer for unknown storage device %u", deviceId);
    status = ctt_storage_transfer_response(message, OS_ENOENT, 0);
    if (status != 0) {
        ERROR("SD disks: sending the answer for storage device %u failed: %i", deviceId, status);
    }
}

void
ctt_storage_flush_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    SDDiskEntry_t* entry;
    oserr_t        oserr = OS_ENOENT;
    int            status;

    // SDStorageFlush never waits, so it runs under g_diskLock. A request for
    // an unknown or old storage device ID gets OS_ENOENT and never reaches
    // another card.
    usched_mtx_lock(&g_diskLock);
    entry = __FindListedDisk(deviceId);
    if (entry != NULL) {
        oserr = SDStorageFlush(entry->Adapter);
    }
    usched_mtx_unlock(&g_diskLock);

    if (oserr != OS_EOK) {
        WARNING("SD disks: flush for storage device %u failed: %u", deviceId, oserr);
    }
    status = ctt_storage_flush_response(message, oserr);
    if (status != 0) {
        ERROR("SD disks: sending the flush answer for storage device %u failed: %i", deviceId, status);
    }
}
