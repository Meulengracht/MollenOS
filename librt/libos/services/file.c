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
 */

#include <os/services/lookup.h>
#include <os/convert/file.h>
#include <os/convert/grants.h>
#include <gracht/link/vali.h>
#include <internal/_gracht.h>
#include <internal/_io.h>
#include <internal/_utils.h>
#include <io.h>
#include <os/services/file.h>
#include <os/handle.h>
#include <os/mollenos.h>
#include <sys_file_service_client.h>

oserr_t
OSOpenPath(
        _In_  const char*  path,
        _In_  unsigned int flags,
        _In_  unsigned int permissions,
        _Out_ OSHandle_t*  handleOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                  oserr;
    int                      status;
    struct sys_grant_token   wireToken;
    GrantToken_t             token;

    if (path == NULL || handleOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // Try to open the file by directly communicating with the file-service
    status = sys_file_open(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            path,
            flags,
            permissions
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_open_result(GetGrachtClient(), &msg.base, &oserr, &wireToken);
    if (status != 0) {
        return OS_EPROTOCOL;
    }

    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __FromSysGrantToken(&wireToken, &token);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Import supplies the local reference. Closing its last local alias releases
    // the kernel grant; filed closes the filesystem state asynchronously.
    return OSHandleImport(&token, handleOut);
}

oserr_t
OSMakeDirectory(
        _In_ const char*  path,
        _In_ unsigned int permissions)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                  oserr;
    int                      status;

    if (path == NULL) {
        return OS_EINVALPARAMS;
    }

    status = sys_file_mkdir(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            path,
            permissions
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_mkdir_result(GetGrachtClient(), &msg.base, &oserr);
    if (status) {
        return OS_EPROTOCOL;
    }
    return oserr;
}

static void __ToOSDirectoryEntry(struct sys_directory_entry* in, OSDirectoryEntry_t* out)
{
    out->Name = in->name;
    out->ID = in->id;
    out->Flags = in->flags;
    out->Index = in->index;
}

oserr_t
OSReadDirectory(
        _In_ uuid_t              handle,
        _In_ OSDirectoryEntry_t* entry)
{
    struct vali_link_message   msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    struct sys_directory_entry sysEntry;
    oserr_t                    oserr;
    int                        status;

    if (entry == NULL) {
        return OS_EINVALPARAMS;
    }

    status = sys_file_readdir(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            handle
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_readdir_result(GetGrachtClient(), &msg.base, &oserr, &sysEntry);
    if (status) {
        return OS_EPROTOCOL;
    }

    if (oserr == OS_EOK) {
        __ToOSDirectoryEntry(&sysEntry, entry);
    }
    return oserr;
}

oserr_t
OSSeekFile(
        _In_ uuid_t        handle,
        _In_ UInteger64_t* position)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                  oserr;
    int                      status;

    if (position == NULL) {
        return OS_EINVALPARAMS;
    }

    // Try to open the file by directly communicating with the file-service
    status = sys_file_seek(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            handle,
            position->u.LowPart,
            position->u.HighPart
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_seek_result(GetGrachtClient(), &msg.base, &oserr);
    if (status) {
        return OS_EPROTOCOL;
    }
    return oserr;
}

oserr_t
OSUnlinkPath(
        _In_ const char* path)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                  oserr;
    int                      status;

    if (path == NULL ) {
        return OS_EINVALPARAMS;
    }

    status = sys_file_delete(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            path,
            0
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_delete_result(GetGrachtClient(), &msg.base, &oserr);
    if (status) {
        return OS_EPROTOCOL;
    }
    return oserr;
}

oserr_t
OSMoveFile(
        _In_ const char* from,
        _In_ const char* to,
        _In_ bool        copy)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                  oserr;
    int                      status;

    if (from == NULL || to == NULL) {
        return OS_EINVALPARAMS;
    }

    status = sys_file_move(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            from,
            to,
            copy
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_move_result(GetGrachtClient(), &msg.base, &oserr);
    if (status) {
        return OS_EPROTOCOL;
    }
    return oserr;
}

oserr_t
OSLinkPath(
        _In_ const char* from,
        _In_ const char* to,
        _In_ bool        symbolic)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                  oserr;
    int                      status;

    if (from == NULL || to == NULL) {
        return OS_EINVALPARAMS;
    }

    status = sys_file_link(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            from,
            to,
            symbolic
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_link_result(GetGrachtClient(), &msg.base, &oserr);
    if (status) {
        return OS_EPROTOCOL;
    }
    return oserr;
}

oserr_t
OSGetFilePosition(
        _In_ uuid_t        handle,
        _In_ UInteger64_t* position)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    UInteger64_t             value;
    oserr_t                  oserr;
    int                      status;

    if (position == NULL) {
        return OS_EINVALPARAMS;
    }

    // Try to open the file by directly communicating with the file-service
    status = sys_file_get_position(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            handle
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_get_position_result(
            GetGrachtClient(), &msg.base, &oserr,
            &value.u.LowPart,
            &value.u.HighPart
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    if (oserr == OS_EOK) {
        *position = value;
    }
    return oserr;
}

oserr_t
OSGetFileSize(
        _In_ uuid_t        handle,
        _In_ UInteger64_t* size)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    UInteger64_t             value;
    oserr_t                  oserr;
    int                      status;

    if (size == NULL) {
        return OS_EINVALPARAMS;
    }

    // Try to open the file by directly communicating with the file-service
    status = sys_file_get_size(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            handle
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_get_size_result(
            GetGrachtClient(), &msg.base, &oserr,
            &value.u.LowPart,
            &value.u.HighPart
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    if (oserr == OS_EOK) {
        *size = value;
    }
    return oserr;
}

oserr_t
OSSetFileSize(
        _In_ uuid_t        handle,
        _In_ UInteger64_t* size)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                  oserr;
    int                      status;

    if (size == NULL) {
        return OS_EINVALPARAMS;
    }

    status = sys_file_set_size(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            handle,
            size->u.LowPart,
            size->u.HighPart
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_set_size_result(GetGrachtClient(), &msg.base, &oserr);
    if (status) {
        return OS_EPROTOCOL;
    }
    return oserr;
}

oserr_t
OSFlushFile(
    _In_ uuid_t handle)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                  oserr;
    int                      status;

    status = sys_file_flush(
        GetGrachtClient(),
        &msg.base,
        __crt_process_id(),
        handle
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_flush_result(GetGrachtClient(), &msg.base, &oserr);
    if (status) {
        return OS_EPROTOCOL;
    }
    return oserr;
}

oserr_t
SetFileSizeFromPath(
        _In_ const char* path,
        _In_ size_t      size)
{
    oserr_t oserr;
    int     fd;
    
    if (!path) {
        return OS_EINVALPARAMS;
    }

    fd = open(path, O_RDWR);
    if (fd == -1) {
        return OsErrToErrNo(fd);
    }

    oserr = SetFileSizeFromFd(fd, size);

    close(fd);
    return oserr;
}

oserr_t
SetFileSizeFromFd(
        _In_ int    fileDescriptor,
        _In_ size_t size)
{
    stdio_handle_t* handle = stdio_handle_acquire(fileDescriptor);
    uuid_t          fileHandle;
    UInteger64_t    value;

    if (stdio_handle_signature(handle) != FILE_SIGNATURE) {
        stdio_handle_release(handle);
        return OS_EINVALPARAMS;
    }

    // filed only needs the ID of the file, so the use is given back before the
    // wait for the answer.
    fileHandle = handle->OSHandle.ID;
    stdio_handle_release(handle);

    value.QuadPart = size;
    return OSSetFileSize(fileHandle, &value);
}

oserr_t
ChangeFilePermissionsFromPath(
        _In_ const char*  path,
        _In_ unsigned int permissions)
{
    oserr_t oserr;
    int     fd;
    
    if (!path) {
        return OS_EINVALPARAMS;
    }

    fd = open(path, O_RDWR);
    if (fd == -1) {
        return OsErrToErrNo(fd);
    }

    oserr = ChangeFilePermissionsFromFd(fd, permissions);
    
    close(fd);
    return oserr;
}

oserr_t
ChangeFilePermissionsFromFd(
        _In_ int          fileDescriptor,
        _In_ unsigned int permissions)
{
    OSFileDescriptor_t descriptor;
    oserr_t            status;

    status = GetFileInformationFromFd(fileDescriptor, &descriptor);
    if (status != OS_EOK) {
        return status;
    } else if (descriptor.Permissions == permissions) {
        return OS_EOK;
    }
    
    // Handle access flags are not inode permissions. The file-service
    // protocol currently has no metadata-permission setter.
    return OS_ENOTSUPPORTED;
}

oserr_t
ChangeFileHandleAccessFromFd(
        _In_ int          fileDescriptor,
        _In_ unsigned int access)
{
    struct vali_link_message msg    = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    stdio_handle_t*          handle = stdio_handle_acquire(fileDescriptor);
    uuid_t                   fileHandle;
    oserr_t                  oserr;
    int                      status;

    if (stdio_handle_signature(handle) != FILE_SIGNATURE) {
        stdio_handle_release(handle);
        return OS_EINVALPARAMS;
    }

    // filed only needs the ID of the file, so the use is given back before the
    // wait for the answer.
    fileHandle = handle->OSHandle.ID;
    stdio_handle_release(handle);

    status = sys_file_set_access(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            fileHandle,
            access
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_set_access_result(GetGrachtClient(), &msg.base, &oserr);
    if (status) {
        return OS_EPROTOCOL;
    }
    return oserr;
}

oserr_t
GetFileLink(
        _In_ const char* path,
        _In_ char*       linkPathBuffer,
        _In_ size_t      bufferLength)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                  oserr;
    int                      status;
    
    if (!path || !linkPathBuffer || bufferLength == 0) {
        return OS_EINVALPARAMS;
    }

    status = sys_file_fstat_link(GetGrachtClient(), &msg.base, __crt_process_id(), path);
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_fstat_link_result(GetGrachtClient(), &msg.base, &oserr, linkPathBuffer, bufferLength);
    if (status) {
        return __GrachtResultError();
    }
    return oserr;
}

oserr_t
GetFilePathFromFd(
    _In_ int    fileDescriptor,
    _In_ char*  buffer,
    _In_ size_t maxLength)
{
    struct vali_link_message msg    = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    stdio_handle_t*          handle = stdio_handle_acquire(fileDescriptor);
    uuid_t                   fileHandle;
    oserr_t                  oserr;
    int                      status;

    if (stdio_handle_signature(handle) != FILE_SIGNATURE) {
        stdio_handle_release(handle);
        return OS_EINVALPARAMS;
    }

    // filed only needs the ID of the file, so the use is given back before the
    // wait for the answer.
    fileHandle = handle->OSHandle.ID;
    stdio_handle_release(handle);
    
    status = sys_file_get_path(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            fileHandle
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_get_path_result(GetGrachtClient(), &msg.base, &oserr, buffer, maxLength);
    if (status) {
        return __GrachtResultError();
    }
    return oserr;
}

oserr_t
GetStorageInformationFromPath(
        _In_ const char*            path,
        _In_ int                    followLinks,
        _In_ OSStorageDescriptor_t* descriptor)
{
    struct vali_link_message   msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                    oserr;
    int                        status;
    struct sys_disk_descriptor gdescriptor;
    
    if (descriptor == NULL || path == NULL) {
        return OS_EINVALPARAMS;
    }

    status = sys_file_ststat_path(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            path,
            followLinks
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_ststat_path_result(GetGrachtClient(), &msg.base, &oserr, &gdescriptor);
    if (status) {
        return OS_EPROTOCOL;
    }

    if (oserr == OS_EOK) {
        from_sys_disk_descriptor(&gdescriptor, descriptor);
    }
    return oserr;
}

oserr_t
GetStorageInformationFromFd(
        _In_ int                    fileDescriptor,
        _In_ OSStorageDescriptor_t* descriptor)
{
    struct vali_link_message   msg    = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    stdio_handle_t*            handle = stdio_handle_acquire(fileDescriptor);
    uuid_t                     fileHandle;
    oserr_t                    oserr;
    int                        status;
    struct sys_disk_descriptor gdescriptor;

    if (descriptor == NULL || stdio_handle_signature(handle) != FILE_SIGNATURE) {
        stdio_handle_release(handle);
        return OS_EINVALPARAMS;
    }

    // filed only needs the ID of the file, so the use is given back before the
    // wait for the answer.
    fileHandle = handle->OSHandle.ID;
    stdio_handle_release(handle);

    status = sys_file_ststat(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            fileHandle
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_ststat_result(GetGrachtClient(), &msg.base, &oserr, &gdescriptor);
    if (status) {
        return OS_EPROTOCOL;
    }

    if (oserr == OS_EOK) {
        from_sys_disk_descriptor(&gdescriptor, descriptor);
        sys_disk_descriptor_destroy(&gdescriptor);
    }
    return oserr;
}

oserr_t
GetFileSystemInformationFromPath(
        _In_ const char*               path,
        _In_ int                       followLinks,
        _In_ OSFileSystemDescriptor_t* descriptor)
{
    struct vali_link_message         msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                          oserr;
    int                              status;
    struct sys_filesystem_descriptor gdescriptor;
    
    if (descriptor == NULL || path == NULL) {
        return OS_EINVALPARAMS;
    }
    
    status = sys_file_fsstat_path(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            path,
            followLinks
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_fsstat_path_result(GetGrachtClient(), &msg.base, &oserr, &gdescriptor);
    if (status) {
        return OS_EPROTOCOL;
    }

    if (oserr == OS_EOK) {
        from_sys_filesystem_descriptor(&gdescriptor, descriptor);
        sys_filesystem_descriptor_destroy(&gdescriptor);
    }
    return oserr;
}

oserr_t
GetFileSystemInformationFromFd(
        _In_ int                       fileDescriptor,
        _In_ OSFileSystemDescriptor_t* descriptor)
{
    struct vali_link_message         msg    = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    stdio_handle_t*                  handle = stdio_handle_acquire(fileDescriptor);
    uuid_t                           fileHandle;
    oserr_t                          oserr;
    int                              status;
    struct sys_filesystem_descriptor gdescriptor;

    if (descriptor == NULL || stdio_handle_signature(handle) != FILE_SIGNATURE) {
        stdio_handle_release(handle);
        return OS_EINVALPARAMS;
    }

    // filed only needs the ID of the file, so the use is given back before the
    // wait for the answer.
    fileHandle = handle->OSHandle.ID;
    stdio_handle_release(handle);
    
    status = sys_file_fsstat(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            fileHandle
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_fsstat_result(GetGrachtClient(), &msg.base, &oserr, &gdescriptor);
    if (status) {
        return OS_EPROTOCOL;
    }

    if (oserr == OS_EOK) {
        from_sys_filesystem_descriptor(&gdescriptor, descriptor);
        sys_filesystem_descriptor_destroy(&gdescriptor);
    }
    return oserr;
}

oserr_t
GetFileInformationFromPath(
        _In_ const char*         path,
        _In_ int                 followLinks,
        _In_ OSFileDescriptor_t* descriptor)
{
    struct vali_link_message   msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                    oserr;
    int                        status;
    struct sys_file_descriptor gdescriptor;
    
    if (descriptor == NULL || path == NULL) {
        return OS_EINVALPARAMS;
    }
    
    status = sys_file_fstat_path(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            path,
            followLinks
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_fstat_path_result(GetGrachtClient(), &msg.base, &oserr, &gdescriptor);
    if (status) {
        return OS_EPROTOCOL;
    }

    if (oserr == OS_EOK) {
        from_sys_file_descriptor(&gdescriptor, descriptor);
        sys_file_descriptor_destroy(&gdescriptor);
    }
    return oserr;
}

oserr_t
GetFileInformationFromFd(
        _In_ int                 fileDescriptor,
        _In_ OSFileDescriptor_t* descriptor)
{
    struct vali_link_message   msg    = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    stdio_handle_t*            handle = stdio_handle_acquire(fileDescriptor);
    uuid_t                     fileHandle;
    oserr_t                    oserr;
    int                        status;
    struct sys_file_descriptor gdescriptor;

    if (descriptor == NULL || stdio_handle_signature(handle) != FILE_SIGNATURE) {
        stdio_handle_release(handle);
        return OS_EINVALPARAMS;
    }

    // filed only needs the ID of the file, so the use is given back before the
    // wait for the answer.
    fileHandle = handle->OSHandle.ID;
    stdio_handle_release(handle);

    status = sys_file_fstat(
            GetGrachtClient(),
            &msg.base,
            __crt_process_id(),
            fileHandle
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_fstat_result(GetGrachtClient(), &msg.base, &oserr, &gdescriptor);
    if (status) {
        return OS_EPROTOCOL;
    }

    if (oserr == OS_EOK) {
        from_sys_file_descriptor(&gdescriptor, descriptor);
        sys_file_descriptor_destroy(&gdescriptor);
    }
    return oserr;
}
