/**
 * MollenOS
 *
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
 * General File System (MFS) Driver
 *  - Contains the implementation of the MFS driver for mollenos
 */

//#define __TRACE

#include <ddk/utils.h>
#include <ddk/fs/common.h>
#include <os/shm.h>
#include "mfs.h"
#include <stdlib.h>
#include <string.h>

static inline void
__StoreRecord(
        _In_ FileSystemMFS_t* mfs,
        _In_ FileRecord_t*    record,
        _In_ uint32_t         currentBucket,
        _In_ uint32_t         bucketLength,
        _In_ size_t           bucketIndex,
        _In_ MFSEntry_t*      entry)
{
    MfsFileRecordToVfsFile(mfs, record, entry);

    // Save where in the directory we found it
    entry->DirectoryBucket = currentBucket;
    entry->DirectoryLength = bucketLength;
    entry->DirectoryIndex  = bucketIndex;

    // A handle opened on the record starts at the start of its data
    MFSEntryResetPosition(entry);
}

static oserr_t
__ReadCurrentBucket(
        _In_ FileSystemMFS_t* mfs,
        _In_ uint32_t         currentBucket,
        _In_ MapRecord_t*     mapRecord)
{
    oserr_t osStatus;
    size_t  sectorsTransferred;

    // Get the length of the bucket
    osStatus = MFSBucketMapGetLengthAndLink(mfs, currentBucket, mapRecord);
    if (osStatus != OS_EOK) {
        ERROR("__ReadCurrentBucket: failed to get length of bucket %u", currentBucket);
        return osStatus;
    }

    if (!mapRecord->Length) {
        ERROR("__ReadCurrentBucket: length of bucket %u was 0", currentBucket);
        return OS_EUNKNOWN;
    }

    // Start out by loading the bucket buffer with data
    osStatus = FSStorageRead(
            &mfs->Storage,
            mfs->TransferBuffer.ID,
            0,
            &(UInteger64_t) { .QuadPart = MFS_GETSECTOR(mfs, currentBucket) },
            MFS_SECTORCOUNT(mfs, mapRecord->Length),
            &sectorsTransferred
    );
    if (osStatus != OS_EOK) {
        ERROR("__ReadCurrentBucket: failed to read directory-bucket %u", currentBucket);
    }

    return osStatus;
}

// Zeroes every bucket of the chain that starts at bucket. MFSBucketMapAllocate
// takes buckets from the free list one run at a time. When the free list is
// in pieces, the buckets come as several runs linked in the bucket map, and
// the record it returns only describes the first run. The chain of a new
// allocation ends with MFS_ENDOFCHAIN.
static oserr_t
__ZeroBucketChain(
        _In_ FileSystemMFS_t* mfs,
        _In_ uint32_t         bucket)
{
    MapRecord_t run;
    oserr_t     oserr;

    while (bucket != MFS_ENDOFCHAIN) {
        oserr = MFSBucketMapGetLengthAndLink(mfs, bucket, &run);
        if (oserr != OS_EOK) {
            ERROR("__ZeroBucketChain failed to get the length of bucket %u: %u", bucket, oserr);
            return oserr;
        }

        oserr = MfsZeroBucket(mfs, bucket, run.Length);
        if (oserr != OS_EOK) {
            ERROR("__ZeroBucketChain failed to zero bucket %u (length %u): %u", bucket, run.Length, oserr);
            return oserr;
        }
        bucket = run.Link;
    }
    return OS_EOK;
}

// Adds buckets to the end of a directory. The new buckets are zeroed before
// the directory links to them, every run of them (see __ZeroBucketChain). If
// the link came first and zeroing failed, the directory would read the old
// bucket contents as records. A failure after the allocation leaves the
// allocated buckets unused (lost space), but the directory itself stays as it
// was.
// Only the link of currentBucket changes. Its length stays, as the search
// reads that many buckets of records from it. MFSBucketMapAllocate has already
// stored the length of the new buckets, and mapRecord returns their first
// bucket and length, so the search can go on in them.
static oserr_t
__ExpandDirectory(
        _In_ FileSystemMFS_t* mfs,
        _In_ uint32_t         currentBucket,
        _In_ MapRecord_t*     mapRecord)
{
    oserr_t oserr;

    oserr = MFSBucketMapAllocate(mfs, MFS_DIRECTORYEXPANSION, mapRecord);
    if (oserr != OS_EOK) {
        ERROR("__ExpandDirectory failed to allocate bucket for expansion: %u", oserr);
        return oserr;
    }

    oserr = __ZeroBucketChain(mfs, mapRecord->Link);
    if (oserr != OS_EOK) {
        ERROR("__ExpandDirectory failed to zero the buckets from %u: %u", mapRecord->Link, oserr);
        return oserr;
    }

    oserr = MFSBucketMapSetLinkAndLength(
            mfs,
            currentBucket,
            mapRecord->Link,
            0,
            false
    );
    if (oserr != OS_EOK) {
        ERROR("__ExpandDirectory failed to update bucket-link for expansion: %u", oserr);
    }
    return oserr;
}

// Gives an empty directory its first buckets. The steps are:
// 1. Allocate the buckets.
// 2. Zero them, every run of them, so they hold no records.
// 3. Store the buckets in the directory's record.
// The record is updated last, so a directory never points at buckets that were
// not zeroed. If a step fails, the error is returned and entry keeps its old
// values, which match the record on disk. Buckets allocated before the failure
// stay allocated and unused (lost space).
static oserr_t
__InitiateDirectory(
        _In_ FileSystemMFS_t* mfs,
        _In_ MFSEntry_t*      entry,
        _In_ uint32_t*        bucketOut)
{
    MapRecord_t record;
    MFSEntry_t  previous;
    oserr_t     oserr;
    TRACE("__InitiateDirectory(entry=%ms)", entry->Name);

    oserr = MFSBucketMapAllocate(mfs, MFS_DIRECTORYEXPANSION, &record);
    if (oserr != OS_EOK) {
        ERROR("__InitiateDirectory failed to allocate bucket for expansion: %u", oserr);
        return oserr;
    }
    TRACE("__InitiateDirectory allocated %u of length %u", record.Link, record.Length);

    oserr = __ZeroBucketChain(mfs, record.Link);
    if (oserr != OS_EOK) {
        ERROR("__InitiateDirectory failed to zero the buckets from %u: %u", record.Link, oserr);
        return oserr;
    }

    // Update the bucket info in the stored record, and the read context
    memcpy(&previous, entry, sizeof(MFSEntry_t));
    entry->StartBucket = record.Link;
    entry->StartLength = record.Length;
    entry->DataBucketPosition = record.Link;
    entry->DataBucketLength = record.Length;

    oserr = MfsUpdateRecord(mfs, entry, MFS_ACTION_UPDATE);
    if (oserr != OS_EOK) {
        ERROR("__InitiateDirectory failed to update bucket-link for expansion: %u", oserr);
        entry->StartBucket = previous.StartBucket;
        entry->StartLength = previous.StartLength;
        entry->DataBucketPosition = previous.DataBucketPosition;
        entry->DataBucketLength = previous.DataBucketLength;
        return oserr;
    }

    *bucketOut = record.Link;
    return OS_EOK;
}

/**
 * Finds an entry matching the name given, or returns a free entry. A guarantee of a free entry can only be made
 * if the <allowExpansion> is set to a non-zero value.
 *
 * The return value only reports whether the search worked. A missing name
 * comes back as OS_EOK with MFS_SEARCH_MISSING, so a disk error can never be
 * taken for a missing name. A storage driver that lost its disk fails reads
 * and writes with OS_ENOENT, the code a missing name used to have.
 *
 * @param mfs               [In] A pointer to an instance of the mfs data.
 * @param directory         [In] The directory that should be searched.
 * @param entryName         [In] Name of the entry that we are searchin for.
 * @param allowExpansion    [In] Whether or not we can expand the directory if no free entry was found.
 * @param resultEntry       [In] A pointer to an MfsEntry_t structure where the found entry can be stored.
 * @param searchResultOut   [Out] Set to the outcome of the search when OS_EOK is returned.
 * @return                  OS_EOK if the search finished, or the error of the disk operation
 *                          or allocation that failed.
 */
static oserr_t
__FindEntryOrFreeInDirectory(
        _In_  FileSystemMFS_t*      mfs,
        _In_  MFSEntry_t*           directory,
        _In_  mstring_t*            entryName,
        _In_  int                   allowExpansion,
        _In_  MFSEntry_t*           resultEntry,
        _Out_ enum MFSSearchResult* searchResultOut)
{
    uint32_t currentBucket = directory->StartBucket;
    oserr_t  oserr;
    TRACE("__FindEntryOrFreeInDirectory(name=%ms, expand=%i)", entryName, allowExpansion);

    // Handle the zero case where a directory is completely empty. In that
    // case a directory will have a Bucket of MFS_ENDOFCHAIN. In that case,
    // if expansion is allowed, we must allocate a new bucket for it first.
    if (currentBucket == MFS_ENDOFCHAIN) {
        if (!allowExpansion) {
            *searchResultOut = MFS_SEARCH_MISSING;
            return OS_EOK;
        }
        oserr = __InitiateDirectory(mfs, directory, &currentBucket);
        if (oserr != OS_EOK) {
            ERROR("__FindEntryOrFreeInDirectory failed to set up directory %ms: %u", directory->Name, oserr);
            return oserr;
        }
    }

    // Mark the bucket invalid, we use this as a loop indicator
    resultEntry->DirectoryBucket = MFS_ENDOFCHAIN;

    // iterate untill end of folder with two tasks in mind, either find matching entry
    // or one that's free, so we can create it
    while (1) {
        FileRecord_t* record = NULL;
        MapRecord_t   link;
        size_t        recordCount;

        TRACE("__FindEntryOrFreeInDirectory: reading bucket %u", currentBucket);
        oserr = __ReadCurrentBucket(mfs, currentBucket, &link);
        if (oserr != OS_EOK) {
            ERROR("__FindEntryOrFreeInDirectory failed to read directory bucket: %u", oserr);
            return oserr;
        }

        // Iterate the records of the run. A record is 1024 bytes, which is two
        // sectors of 512 bytes or a quarter of a 4096-byte sector, so the count
        // comes from the byte size of the run.
        record = (FileRecord_t*)SHMBuffer(&mfs->TransferBuffer);
        recordCount = (MFS_SECTORCOUNT(mfs, link.Length) * mfs->SectorSize) / sizeof(FileRecord_t);
        for (size_t i = 0; i < recordCount; i++) {
            mstring_t* filename;
            int        compareResult;

            // Look for a file-record that's either deleted or
            // if we encounter the end of the file-record table
            if (!(record->Flags & MFS_FILERECORD_INUSE)) {
                if (resultEntry->DirectoryBucket == MFS_ENDOFCHAIN) {
                    TRACE("__FindEntryOrFreeInDirectory free entry stored: %u/%llu", currentBucket, i);
                    resultEntry->DirectoryBucket = currentBucket;
                    resultEntry->DirectoryLength = link.Length;
                    resultEntry->DirectoryIndex  = i;
                }
                record++;
                continue;
            }

            // Convert the filename into a mstring object
            // and try to match it with our token (ignore case)
            filename      = mstr_new_u8((const char*)&record->Name[0]);
            compareResult = mstr_icmp(entryName, filename);
            TRACE("__FindEntryOrFreeInDirectory matching token %ms == %ms: %i",
                  entryName, filename, compareResult);
            mstr_delete(filename);

            if (!compareResult) {
                TRACE("__FindEntryOrFreeInDirectory found!");
                // it was end of path, and the entry exists
                __StoreRecord(
                        mfs,
                        record,
                        currentBucket,
                        link.Length,
                        i,
                        resultEntry
                );
                *searchResultOut = MFS_SEARCH_FOUND;
                return OS_EOK;
            }
            record++;
        }

        // OK when link == MFS_ENDOFCHAIN, then we are at the end of the current directory,
        // and we have to expand it. At this point we can assume that file/directory did not exist
        // and can actually move on to creating the file. If we did not find a free entry while
        // iterating, then we have to expand the directory
        if (link.Link == MFS_ENDOFCHAIN) {
            if (resultEntry->DirectoryBucket == MFS_ENDOFCHAIN && allowExpansion) {
                TRACE("__FindEntryOrFreeInDirectory expanding directory");

                // Expand directory as we have not found a free record
                oserr = __ExpandDirectory(mfs, currentBucket, &link);
                if (oserr != OS_EOK) {
                    ERROR("__FindEntryOrFreeInDirectory failed to expand directory: %u", oserr);
                    return oserr;
                }

                // update free record to reflect the first entry in new bucket
                resultEntry->DirectoryBucket = link.Link;
                resultEntry->DirectoryLength = link.Length;
                resultEntry->DirectoryIndex  = 0;
            }
            TRACE("__FindEntryOrFreeInDirectory didn't exist!");
            *searchResultOut = MFS_SEARCH_MISSING;
            return OS_EOK;
        }

        // Update current bucket pointer
        currentBucket = link.Link;
    }
}

static MFSEntry_t*
__MFSEntryClone(
        _In_ MFSEntry_t* entry)
{
    MFSEntry_t* cloned;
    TRACE("__MFSEntryClone()");

    cloned = malloc(sizeof(MFSEntry_t));
    if (cloned == NULL) {
        return NULL;
    }
    // Start out by cloning all data members
    memcpy(cloned, entry, sizeof(MFSEntry_t));

    // Now correct for allocated members
    cloned->Name = mstr_clone(entry->Name);
    return cloned;
}

static MFSEntry_t*
__MFSEntryNew(
        _In_  mstring_t* name,
        _In_  uint32_t   owner,
        _In_  uint32_t   flags,
        _In_  uint32_t   permissions)
{
    MFSEntry_t* entry;
    TRACE("__MFSEntryNew()");

    entry = malloc(sizeof(MFSEntry_t));
    if (entry == NULL) {
        return NULL;
    }
    memset(entry, 0, sizeof(MFSEntry_t));

    entry->Name = mstr_clone(name);
    if (entry->Name == NULL) {
        free(entry);
        return NULL;
    }

    unsigned int nativeFlags = MFSToNativeFlags(flags);
    entry->StartBucket = MFS_ENDOFCHAIN;
    entry->Flags = flags;
    entry->NativeFlags = nativeFlags | MFS_FILERECORD_INUSE;
    entry->Owner = owner;
    entry->Permissions = permissions;
    return entry;
}

static oserr_t
__CreateEntryInDirectory(
        _In_  FileSystemMFS_t* mfs,
        _In_  mstring_t*       name,
        _In_  uint32_t         owner,
        _In_  uint32_t         flags,
        _In_  uint32_t         permissions,
        _In_  uint64_t         allocatedSize,
        _In_  uint64_t         size,
        _In_  uint32_t         startBucket,
        _In_  uint32_t         startLength,
        _In_  uint32_t         directoryBucket,
        _In_  uint32_t         directoryLength,
        _In_  size_t           directoryIndex,
        _Out_ MFSEntry_t**     entryOut)
{
    MFSEntry_t* entry;
    oserr_t     osStatus;
    TRACE("__CreateEntryInDirectory(name=%ms)", name);

    entry = __MFSEntryNew(name, owner, flags, permissions);
    if (entry == NULL) {
        return OS_EOOM;
    }

    entry->AllocatedSize = allocatedSize;
    entry->ActualSize = size,
    entry->StartBucket = startBucket;
    entry->StartLength = startLength;
    entry->DirectoryBucket = directoryBucket;
    entry->DirectoryLength = directoryLength;
    entry->DirectoryIndex = directoryIndex;

    // FsCreate returns this entry as an open handle, and filed may write on
    // it without a seek. A new file has no buckets, so its data bucket must
    // be MFS_ENDOFCHAIN and not 0, which is the root directory. A move passes
    // the buckets of the source, and the handle then starts in them.
    MFSEntryResetPosition(entry);

    osStatus = MfsUpdateRecord(mfs, entry, MFS_ACTION_CREATE);
    if (osStatus != OS_EOK) {
        mstr_delete(entry->Name);
        free(entry);
        return osStatus;
    }
    TRACE("__CreateEntryInDirectory entry->Name=%ms", entry->Name);
    *entryOut = entry;
    return OS_EOK;
}

static void
__CleanupEntryIterator(
        _In_ MFSEntry_t* entry)
{
    mstr_delete(entry->Name);
}

oserr_t
MfsFindRecord(
        _In_  FileSystemMFS_t*      mfs,
        _In_  MFSEntry_t*           directory,
        _In_  mstring_t*            path,
        _Out_ MFSEntry_t**          entryOut,
        _Out_ enum MFSSearchResult* searchResultOut)
{
    oserr_t              oserr;
    MFSEntry_t           currentEntry;
    mstring_t**          tokens;
    int                  tokenCount;
    enum MFSSearchResult searchResult;
    TRACE("MfsFindRecord(fileSystem=%ms, directory=%ms, path=%ms)",
          mfs->Label, directory->Name, path);

    if (__PathIsRoot(path)) {
        MFSEntry_t* entry = __MFSEntryClone(&mfs->RootEntry);
        if (entry == NULL) {
            return OS_EOOM;
        }
        *entryOut = entry;
        *searchResultOut = MFS_SEARCH_FOUND;
        return OS_EOK;
    }

    tokenCount = mstr_path_tokens(path, &tokens);
    if (tokenCount <= 0) {
        return OS_EINVALPARAMS;
    }

    // Copy the entry we are looking inside, into currentEntry, we will use that
    // one as the iterator.
    memcpy(&currentEntry, directory, sizeof(MFSEntry_t));

    for (int i = 0; i < tokenCount; i++) {
        mstring_t* token = tokens[i];
        bool       isLast = i == (tokenCount - 1);

        // lookup the token in the current folder. A failed search returns the
        // disk error, which is passed on as it is.
        oserr = __FindEntryOrFreeInDirectory(
                mfs, &currentEntry,
                token, 0,
                &currentEntry,
                &searchResult
        );
        if (oserr != OS_EOK) {
            ERROR("MfsFindRecord failed to search for %ms: %u", token, oserr);
            break;
        }

        // If the entry was located, we must do some checks
        if (searchResult == MFS_SEARCH_FOUND) {
            if (isLast) {
                MFSEntry_t* entry = __MFSEntryClone(&currentEntry);
                __CleanupEntryIterator(&currentEntry);
                if (entry == NULL) {
                    return OS_EOOM;
                }
                oserr = OS_EOK;
                *entryOut = entry;
                *searchResultOut = MFS_SEARCH_FOUND;
                break;
            }

            // If we are not at the last entry, then two criterias must be met:
            // 1. The token we found *must* be a directory
            // 2. The directory must have been initialized, otherwise it is empty.
            if (!(currentEntry.NativeFlags & MFS_FILERECORD_DIRECTORY)) {
                TRACE("MfsFindRecord %ms was not a directory", currentEntry.Name);
                oserr = OS_ENOTDIR;
                __CleanupEntryIterator(&currentEntry);
                break;
            }

            if (currentEntry.StartBucket == MFS_ENDOFCHAIN) {
                TRACE("MfsFindRecord %ms was an empty directory", currentEntry.Name);
                oserr = OS_EOK;
                *searchResultOut = MFS_SEARCH_MISSING;
                __CleanupEntryIterator(&currentEntry);
                break;
            }
            __CleanupEntryIterator(&currentEntry);
        } else {
            // Entry was not found
            oserr = OS_EOK;
            *searchResultOut = MFS_SEARCH_MISSING;
            break;
        }
    }

    mstrv_delete(tokens);
    return oserr;
}

oserr_t
MfsLocateRecord(
        _In_  FileSystemMFS_t* mfs,
        _In_  MFSEntry_t*      directory,
        _In_  mstring_t*       path,
        _Out_ MFSEntry_t**     entryOut)
{
    enum MFSSearchResult searchResult;
    oserr_t              oserr;

    oserr = MfsFindRecord(mfs, directory, path, entryOut, &searchResult);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return searchResult == MFS_SEARCH_FOUND ? OS_EOK : OS_ENOENT;
}

oserr_t
MfsCreateRecord(
        _In_  FileSystemMFS_t* mfs,
        _In_  MFSEntry_t*      entry,
        _In_  mstring_t*       name,
        _In_  uint32_t         owner,
        _In_  uint32_t         flags,
        _In_  uint32_t         permissions,
        _In_  uint64_t         allocatedSize,
        _In_  uint64_t         size,
        _In_  uint32_t         startBucket,
        _In_  uint32_t         startLength,
        _Out_ MFSEntry_t**     entryOut)
{
    oserr_t              oserr;
    MFSEntry_t           nextEntry = { 0 };
    enum MFSSearchResult searchResult;

    TRACE("MfsCreateRecord(fileSystem=%ms, flags=0x%x, path=%ms)",
          mfs->Label, flags, name);

    // The search sets up the directory's first bucket or expands it when it
    // has no free record. A failure there (a failed disk write in the bucket
    // map, the master record or the directory record) ends the create, and
    // that error is what the caller gets.
    oserr = __FindEntryOrFreeInDirectory(
            mfs,
            entry,
            name,
            1,
            &nextEntry,
            &searchResult
    );
    if (oserr != OS_EOK) {
        ERROR("MfsCreateRecord failed to find a free record for %ms: %u", name, oserr);
        goto cleanup;
    }

    if (searchResult == MFS_SEARCH_FOUND) {
        oserr = OS_EEXISTS;
        goto cleanup;
    }

    // With expansion allowed, a missing name always comes with a free record.
    if (nextEntry.DirectoryBucket == MFS_ENDOFCHAIN) {
        ERROR("MfsCreateRecord found no free record for %ms", name);
        oserr = OS_EUNKNOWN;
        goto cleanup;
    }

    oserr = __CreateEntryInDirectory(
            mfs,
            name,
            owner,
            flags,
            permissions,
            allocatedSize,
            size,
            startBucket,
            startLength,
            nextEntry.DirectoryBucket,
            nextEntry.DirectoryLength,
            nextEntry.DirectoryIndex,
            entryOut
    );

cleanup:
    __CleanupEntryIterator(&nextEntry);
    TRACE("MfsCreateRecord returns=%u", oserr);
    return oserr;
}
