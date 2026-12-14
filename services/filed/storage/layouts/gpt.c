/**
 * Copyright 2017, Philip Meulengracht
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
 * File Manager Service
 * - Handles all file related services and disk services
 */

#define __TRACE

#include <ddk/utils.h>
#include <ds/guid.h>
#include <vfs/gpt.h>
#include <vfs/storage.h>
#include <stdlib.h>
#include <string.h>

static guid_t g_emptyGuid = GUID_EMPTY;

// Reads the partition entries, one sector at a time, from PartitionTableLBA
// on. Sector numbers count sectors of the disk (storage->Stats.SectorSize), as
// GPT does: on a disk with 4096-byte sectors, one sector holds 32 entries of
// 128 bytes. The table ends at PartitionCount entries or at the first entry
// with an empty type GUID.
oserr_t
GptEnumeratePartitionTable(
        _In_ struct VFSStorage* storage,
        _In_ GptHeader_t*       gptHeader,
        _In_ uuid_t             bufferHandle,
        _In_ void*              buffer)
{
    size_t   sectorSize = storage->Stats.SectorSize;
    size_t   entrySize = gptHeader->PartitionEntrySize;
    uint32_t entriesLeft = gptHeader->PartitionCount;
    uint64_t tableSector = gptHeader->PartitionTableLBA;
    size_t   sectorsRead;
    int      partitionIndex = 0;
    oserr_t  oserr;
    TRACE("GptEnumeratePartitionTable()");

    // No partitions on this disk, skip parse!
    if (!entriesLeft) {
        TRACE("GptEnumeratePartitionTable no partitions present on disk");
        return OS_EOK;
    }

    // GPT entries are 128 bytes times a power of two. An entry must also fit
    // in one sector, as the table is read one sector at a time.
    if (entrySize < sizeof(GptPartitionEntry_t) || (entrySize & (entrySize - 1)) != 0 ||
        entrySize > sectorSize) {
        WARNING("GptEnumeratePartitionTable partition entries of %u bytes are not supported (sector size %u)",
                (uint32_t)entrySize, (uint32_t)sectorSize);
        return OS_EUNKNOWN;
    }

    while (entriesLeft) {
        oserr = storage->Operations.Read(
                storage, bufferHandle, 0,
                &(UInteger64_t) { .QuadPart = tableSector },
                1, &sectorsRead
        );
        if (oserr != OS_EOK) {
            ERROR("GptEnumeratePartitionTable failed to read sector %u of the table: %u",
                  (uint32_t)tableSector, oserr);
            return OS_EUNKNOWN;
        }

        for (size_t i = 0; i < sectorSize && entriesLeft; i += entrySize, entriesLeft--) {
            GptPartitionEntry_t* entry = (GptPartitionEntry_t*)((uint8_t*)buffer + i);
            guid_t               typeGuid;
            guid_t               uniqueId;

            // detect end of table, empty type guid
            guid_parse_raw(&typeGuid, &entry->PartitionTypeGUID[0]);
            if (!guid_cmp(&typeGuid, &g_emptyGuid)) {
                return OS_EOK;
            }

            guid_parse_raw(&uniqueId, &entry->PartitionGUID[0]);
            UInteger64_t startSector = {
                    .QuadPart = entry->StartLBA
            };
            oserr = VFSStorageRegisterAndSetupPartition(
                    storage,
                    partitionIndex,
                    &startSector,
                    &uniqueId,
                    NULL,
                    &typeGuid,
                    UUID_INVALID,
                    NULL
            );
            // The setup logs its own lines. A partition without a module
            // returns OS_EOK. An error here means the partition could not be
            // set up, and the next partitions are still read.
            if (oserr != OS_EOK) {
                TRACE("GptEnumeratePartitionTable partition %i at sector %u is not mounted: %u",
                        partitionIndex, (uint32_t)entry->StartLBA, oserr);
            }
            partitionIndex++;
        }
        tableSector++;
    }
    return OS_EOK;
}

oserr_t
GptValidateHeader(
        _In_ GptHeader_t* gptHeader)
{
    TRACE("GptValidateHeader()");

    // Check for matching signature, probably the most important for this to determine
    // whether the GPT is present
    if (memcmp(&gptHeader->Signature[0], GPT_SIGNATURE, 8) != 0) {
        return OS_ENOENT;
    }

    if (gptHeader->Revision != GPT_REVISION || gptHeader->HeaderSize < 92 ||
        gptHeader->Reserved != 0) {
        WARNING("GptValidateHeader header data was corrupt");
        WARNING("GptValidateHeader revision=0x%x, headerSize=%u, reserved=%u",
                gptHeader->Revision, gptHeader->HeaderSize, gptHeader->Reserved);
        return OS_EUNKNOWN;
    }

    // Perform CRC check of header
    // @todo

    return OS_EOK;
}

oserr_t
GptEnumerate(
        _In_ struct VFSStorage* storage,
        _In_ uuid_t             bufferHandle,
        _In_ void*              buffer)
{
    GptHeader_t* gpt;
    size_t       sectorsRead;
    oserr_t      oserr;

    TRACE("GptEnumerate()");

    // Start out by reading the gpt-header to detect whether there is a valid GPT table
    UInteger64_t sector = {
            .QuadPart = 1
    };
    oserr = storage->Operations.Read(storage, bufferHandle, 0, &sector, 1, &sectorsRead);
    if (oserr != OS_EOK) {
        return OS_EUNKNOWN;
    }

    // Allocate a buffer where we can store a copy of the mbr
    // it might be overwritten by recursion here
    gpt = (GptHeader_t *)malloc(sizeof(GptHeader_t));
    if (!gpt) {
        return OS_EOOM;
    }
    memcpy(gpt, buffer, sizeof(GptHeader_t));

    oserr = GptValidateHeader(gpt);
    if (oserr == OS_EOK) {
        oserr = GptEnumeratePartitionTable(storage, gpt, bufferHandle, buffer);
    }
    free(gpt);
	return oserr;
}
