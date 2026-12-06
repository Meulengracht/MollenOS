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
 * The list of file-backed mounts (an image file mounted on a directory, see
 * __MountFile in mount.c). Device-backed storage is on the disk list in
 * storage.c. These mounts are on no other list, and a shutdown needs this one
 * to unmount them.
 */

#define __TRACE

#include <ddk/utils.h>
#include <ds/list.h>
#include <os/usched/mutex.h>
#include <stdlib.h>
#include <vfs/shutdown.h>
#include <vfs/storage.h>
#include <vfs/vfs.h>

// One file-backed mount, with the two handles it holds in the caller's scope.
struct __FileMount {
    element_t          Header;
    struct VFS*        Scope;
    uuid_t             AtHandle;
    uuid_t             FileHandle;
    struct VFSStorage* Storage;
};

// The newest mount is at the back, so a shutdown unmounts a mount before the
// ones it may sit on.
static list_t            g_fileMounts = LIST_INIT;
static struct usched_mtx g_fileMountsLock;

void
VFSFileMountsStartup(void)
{
    usched_mtx_init(&g_fileMountsLock, USCHED_MUTEX_PLAIN);
}

oserr_t
VFSFileMountAdd(
        _In_ struct VFS*        scope,
        _In_ uuid_t             atHandle,
        _In_ uuid_t             fileHandle,
        _In_ struct VFSStorage* storage)
{
    struct __FileMount* mount;

    mount = malloc(sizeof(struct __FileMount));
    if (mount == NULL) {
        return OS_EOOM;
    }
    ELEMENT_INIT(&mount->Header, 0, mount);
    mount->Scope = scope;
    mount->AtHandle = atHandle;
    mount->FileHandle = fileHandle;
    mount->Storage = storage;

    // The shutdown check and the insert happen under the same lock as
    // VFSFileMountsShutdown takes the mounts off. A mount is then either on
    // the list before the shutdown empties it, or refused.
    usched_mtx_lock(&g_fileMountsLock);
    if (VFSShutdownGetState() != VFSShutdownNone) {
        usched_mtx_unlock(&g_fileMountsLock);
        free(mount);
        VFSShutdownLogRefusal(VFSShutdownRefusedMount);
        return OS_EBUSY;
    }
    list_append(&g_fileMounts, &mount->Header);
    usched_mtx_unlock(&g_fileMountsLock);
    return OS_EOK;
}

static struct __FileMount*
__TakeNewestMount(void)
{
    struct __FileMount* mount = NULL;
    element_t*          newest;

    usched_mtx_lock(&g_fileMountsLock);
    newest = list_back(&g_fileMounts);
    if (newest != NULL) {
        mount = newest->value;
        if (list_remove(&g_fileMounts, newest) != 0) {
            ERROR("VFSFileMountsShutdown the mount of file %u was not on the list", mount->FileHandle);
        }
    }
    usched_mtx_unlock(&g_fileMountsLock);
    return mount;
}

// Unmounts one file-backed mount. The directory stops leading into the
// mounted filesystem first, then the filesystem is unmounted and flushed, and
// last the image file and the directory are closed, which writes the image
// file's record on the filesystem below. Returns the first error.
static oserr_t
__UnmountFileMount(
        _In_ struct __FileMount* mount)
{
    oserr_t firstError = OS_EOK;
    oserr_t oserr;

    // OS_EINVALPARAMS means the directory was already unmounted by a client
    // (sys_mount unmount), which leaves the storage in place.
    oserr = VFSNodeUnmount(mount->Scope, mount->AtHandle);
    if (oserr != OS_EOK && oserr != OS_EINVALPARAMS) {
        WARNING("VFSFileMountsShutdown failed to unmount the directory of file %u: %u", mount->FileHandle, oserr);
        firstError = oserr;
    }

    oserr = VFSStorageTeardown(mount->Storage, 0);
    if (oserr != OS_EOK) {
        ERROR("VFSFileMountsShutdown the filesystem of file %u failed to unmount: %u", mount->FileHandle, oserr);
        if (firstError == OS_EOK) {
            firstError = oserr;
        }
    }

    oserr = VFSNodeClose(mount->Scope, mount->FileHandle);
    if (oserr != OS_EOK) {
        ERROR("VFSFileMountsShutdown failed to close file %u: %u", mount->FileHandle, oserr);
        if (firstError == OS_EOK) {
            firstError = oserr;
        }
    }

    oserr = VFSNodeClose(mount->Scope, mount->AtHandle);
    if (oserr != OS_EOK) {
        WARNING("VFSFileMountsShutdown failed to close the directory of file %u: %u", mount->FileHandle, oserr);
        if (firstError == OS_EOK) {
            firstError = oserr;
        }
    }
    return firstError;
}

oserr_t
VFSFileMountsShutdown(void)
{
    struct __FileMount* mount;
    oserr_t             firstError = OS_EOK;
    oserr_t             oserr;

    // The unmount waits for the filesystem modules, so it runs without the
    // list lock.
    while ((mount = __TakeNewestMount()) != NULL) {
        TRACE("VFSFileMountsShutdown unmounting file %u", mount->FileHandle);
        oserr = __UnmountFileMount(mount);
        if (oserr != OS_EOK && firstError == OS_EOK) {
            firstError = oserr;
        }
        free(mount);
    }
    return firstError;
}
