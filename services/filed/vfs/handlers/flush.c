/**
 * Copyright 2022, Philip Meulengracht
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

#include <ddk/utils.h>
#include <vfs/vfs.h>
#include "../private.h"

oserr_t VFSNodeFlush(uuid_t fileHandle)
{
    struct VFSNodeHandle* handle;
    struct VFS*           nodeVfs;
    oserr_t               oserr;

    oserr = VFSNodeHandleGet(fileHandle, &handle);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // We only support the flush operation on regular files.
    if (!__NodeIsFile(handle->Node)) {
        oserr = OS_ENOTSUPPORTED;
        goto cleanup;
    }

    // Flush is not a required operation for the filesystem to support.
    nodeVfs = handle->Node->FileSystem;
    if (nodeVfs->Interface->Operations.Flush == NULL) {
        oserr = OS_ENOTSUPPORTED;
        goto cleanup;
    }

    // The node lock is taken as a reader, the same way VFSNodeWrite takes
    // it. Writes on the node may run at the same time. The filesystem only
    // covers writes that were answered before the flush arrived.
    usched_rwlock_r_lock(&handle->Node->Lock);
    oserr = nodeVfs->Interface->Operations.Flush(
            nodeVfs->Interface,
            nodeVfs->Data,
            handle->Data
    );
    usched_rwlock_r_unlock(&handle->Node->Lock);
    if (oserr != OS_EOK) {
        WARNING("VFSNodeFlush failed to flush %ms: %u", handle->Node->Name, oserr);
    }

cleanup:
    VFSNodeHandlePut(handle);
    return oserr;
}
