/**
 * Copyright 2021, Philip Meulengracht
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

#ifndef __VFS_MODULE_H__
#define __VFS_MODULE_H__

#include <ds/list.h>
#include <ddk/fs/filesystem.h>
#include <os/osdefs.h>
#include <os/types/grants.h>
#include <os/usched/mutex.h>

struct VFSInterface;

typedef oserr_t (*FsInitialize_t)(struct VFSInterface*, struct VFSStorageParameters*, void** instanceData);
typedef oserr_t (*FsDestroy_t)(struct VFSInterface*, void* instanceData, unsigned int unmountFlags);
typedef oserr_t (*FsOpen_t)(struct VFSInterface*, void* instanceData, mstring_t* path, void** dataOut);
typedef oserr_t (*FsCreate_t)(struct VFSInterface*, void* instanceData, void* data, mstring_t* name, uint32_t owner, uint32_t flags, uint32_t permissions, void** dataOut);
typedef oserr_t (*FsClose_t)(struct VFSInterface*, void* instanceData, void* data);
typedef oserr_t (*FsStat_t)(struct VFSInterface*, void* instanceData, struct VFSStatFS*);
typedef oserr_t (*FsLink_t)(struct VFSInterface*, void* instanceData, void* data, mstring_t* linkName, mstring_t* linkTarget, int symbolic);
typedef oserr_t (*FsUnlink_t)(struct VFSInterface*, void* instanceData, mstring_t* path);
typedef oserr_t (*FsReadLink_t)(struct VFSInterface*, void* instanceData, mstring_t* path, mstring_t** pathOut);
typedef oserr_t (*FsMove_t)(struct VFSInterface*, void* instanceData, mstring_t* from, mstring_t* to, int copy);
typedef oserr_t (*FsRead_t)(struct VFSInterface*, void* instanceData, void* data, const SHMTransfer_t* transfer, size_t* unitsRead);
typedef oserr_t (*FsWrite_t)(struct VFSInterface*, void* instanceData, void* data, const SHMTransfer_t* transfer, size_t* unitsWritten);
typedef oserr_t (*FsTruncate_t)(struct VFSInterface*, void* instanceData, void* data, uint64_t size);
typedef oserr_t (*FsSeek_t)(struct VFSInterface*, void* instanceData, void* data, uint64_t absolutePosition, uint64_t* absolutePositionOut);
typedef oserr_t (*FsFlush_t)(struct VFSInterface*, void* instanceData, void* data);

struct VFSOperations {
    FsInitialize_t      Initialize;
    FsDestroy_t         Destroy;
    FsStat_t            Stat;

    FsOpen_t            Open;
    FsClose_t           Close;
    FsLink_t            Link;
    FsUnlink_t          Unlink;
    FsReadLink_t        ReadLink;
    FsCreate_t          Create;
    FsMove_t            Move;

    FsTruncate_t        Truncate;
    FsRead_t            Read;
    FsWrite_t           Write;
    FsSeek_t            Seek;
    FsFlush_t           Flush;
};

struct VFSInterface {
    uuid_t               DriverID;
    struct usched_mtx    Lock;
    struct VFSOperations Operations;
};

/**
 * @brief
 * @return
 */
extern oserr_t VFSInterfaceStartup(void);

/**
 * @brief
 * @return
 */
extern struct VFSInterface*
MemFSNewInterface(void);

/**
 * @brief
 *
 * @param type
 * @param dllHandle
 * @param operations
 * @return
 */
struct VFSInterface*
VFSInterfaceNew(
        _In_  uuid_t                driverID,
        _In_  struct VFSOperations* operations);

/**
 * @brief Loads the appropriate filesystem driver for given type.
 *
 * @param type         [In]  The type of filesystem to load, for example "mfs". Must not be NULL.
 * @param interfaceOut [Out] Receives the new interface on success.
 * @return OS_EOK on success, OS_EINVALPARAMS if type or interfaceOut is NULL,
 *         OS_ENOENT if no module handles the type (normal, for example "fat"),
 *         OS_EUNKNOWN if the type has a module but it could not be started,
 *         or OS_EOOM if the interface could not be allocated.
 */
extern oserr_t
VFSInterfaceLoadInternal(
        _In_  const char*            type,
        _Out_ struct VFSInterface**  interfaceOut);

/**
 * @brief
 * @param interfaceDriverID
 * @param interfaceOut
 * @return
 */
extern oserr_t
VFSInterfaceLoadDriver(
        _In_  uuid_t                 interfaceDriverID,
        _Out_ struct VFSInterface**  interfaceOut);

/**
 * @brief Unloads the given interface if its reference count reaches 0.
 *
 * @param interface [In] The interface to release a reference on.
 */
extern void
VFSInterfaceDelete(
        _In_ struct VFSInterface* interface);

#endif //!__VFS_MODULE_H__
