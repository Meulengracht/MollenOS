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
 * SD disk list: every disk the module has published, and the
 * ctt_storage handlers that filed calls for them.
 *
 * filed names a disk by its storage device ID. Each new card gets the next ID
 * from one counter that starts at 1 and is never reset, so a request for an
 * old ID never reaches a new card. filed finds a disk by driver ID and device
 * ID together, so these IDs cannot collide with the disks of another driver.
 * All slots of the module share the list, so the serial check also sees the
 * disks of the other hosts.
 *
 * filed mounts each disk at /storage/<Serial>, so no two listed disks may
 * have the same serial. The list is the one place that picks the serial of a
 * new disk: SDDisksAdd checks it against every listed disk and lists the disk
 * in one step under the lock, so two workers cannot pick the same serial.
 *
 * The slot (slot.c) adds its disk before the register request goes to
 * filed, because filed sends its stat query as soon as it accepts the disk.
 * It removes the disk when the disk goes away, before it stops and destroys
 * the adapter.
 *
 * Threading: the handlers (ctt_storage_stat_invocation,
 * ctt_storage_transfer_invocation and ctt_storage_flush_invocation, in
 * disks.c) run in any IPC job. The other functions run on a controller
 * worker, called by the slot. Any number of workers may call them at the
 * same time.
 *
 * Locking: one lock guards the list and the ID counter. The handlers hold it
 * while they call SDStorageDescribe, SDStorageTransfer or SDStorageFlush,
 * and SDDisksRemove takes the disk off the list under the same lock. So once
 * SDDisksRemove returns, no handler is inside that adapter any more, and the
 * slot may stop and destroy it. None of the three adapter calls waits, and
 * nothing else that waits runs under the lock.
 */

#ifndef __SD_DISKS_H__
#define __SD_DISKS_H__

#include <ds/list.h>
#include "storage.h"

/**
 * @brief The place of one disk in the list. The slot keeps one for its
 * current disk, zeroed before first use. All fields are set by SDDisksAdd,
 * cleared by SDDisksRemove and read under the list lock. Adapter is set only
 * while the disk is on the list (SDDisksIsListed).
 */
typedef struct SDDiskEntry {
    // List element. Its key is the storage device ID.
    element_t    Header;
    SDStorage_t* Adapter;
    // Number of the slot in the log, normally the deviced device ID.
    uuid_t       LogId;
} SDDiskEntry_t;

/**
 * @brief Prepare the list lock. The module calls it once from OnLoad, before
 * it registers the ctt_storage protocol and before any slot is created.
 */
__EXTERN void
SDDisksInitialize(void);

/**
 * @brief Hand out a storage device ID that no disk of this module has had
 * before. Each new card gets one.
 *
 * @return The next ID. The first ID is 1.
 */
__EXTERN uuid_t
SDDisksAllocateId(void);

/**
 * @brief Give a new disk a serial that no listed disk has, and put it on the
 * list, so the handlers find it by storageId. Both happen under the list
 * lock, in one step.
 *
 * The serial is the first of these that no listed disk has: the plain
 * serial from the CID ("X"), the serial with the media generation ("X-G2"),
 * or the serial with the storage device ID ("X-D7", see
 * SDStorageSerialSuffix).
 *
 * @param entry Place of the disk in the list. Must stay valid until
 *              SDDisksRemove has returned for it, and must not be on the list.
 * @param adapter The adapter of the disk. Not listed and not reachable by
 *                any other job yet.
 * @param storageId Storage device ID from SDDisksAllocateId. The adapter's
 *                  descriptor carries the same ID.
 * @param logId Number of the slot in the log.
 * @return OS_EOK when the disk is listed. The error of
 *         SDStorageSetSerialSuffix or SDStorageDescribe, or OS_EEXISTS when
 *         every serial is taken (logged). The disk is not listed then.
 */
__EXTERN oserr_t
SDDisksAdd(
    _In_ SDDiskEntry_t* entry,
    _In_ SDStorage_t*   adapter,
    _In_ uuid_t         storageId,
    _In_ uuid_t         logId);

/**
 * @brief Whether a disk is on the list: SDDisksAdd has listed it, and
 * SDDisksRemove has not taken it off yet.
 *
 * @param entry Place of the disk, zeroed before its first use.
 * @return True while the disk is listed.
 */
__EXTERN bool
SDDisksIsListed(
    _In_ SDDiskEntry_t* entry);

/**
 * @brief Take a disk off the list. Once this returns, no handler is inside
 * the adapter and none calls it again, so it may be stopped and destroyed.
 *
 * @param entry A place that SDDisksAdd has put on the list.
 */
__EXTERN void
SDDisksRemove(
    _In_ SDDiskEntry_t* entry);

#endif //!__SD_DISKS_H__
