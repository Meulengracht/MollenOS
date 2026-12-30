/**
 * MollenOS
 *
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
 * Conversions between DDK filesystem types and the structures of the gracht
 * filesystem protocol.
 */

#ifndef __DDK_FS_CONVERT_H__
#define __DDK_FS_CONVERT_H__

#include <ctt_filesystem_service.h>
#include <ddk/fs/filesystem.h>

static inline void
from_fs_setup_params(
    _In_  const struct ctt_fs_setup_params* in,
    _Out_ struct VFSStorageParameters*      out)
{
    switch (in->storage_type) {
        case CTT_FS_SETUP_PARAMS_STORAGE_DEVICE: {
            out->StorageType             = VFSSTORAGE_TYPE_DEVICE;
            out->Storage.Device.DeviceID = in->storage.device.device_id;
            out->Storage.Device.DriverID = in->storage.device.driver_id;
        } break;
        case CTT_FS_SETUP_PARAMS_STORAGE_FILE: {
            out->StorageType           = VFSSTORAGE_TYPE_FILE;
            out->Storage.File.HandleID = in->storage.file.id;
        } break;
        default: break;
    }
    out->Flags                = in->flags;
    out->SectorStart.QuadPart = in->sector;
    out->SectorSize           = 0;
}

static inline void
to_fs_setup_params(
    _In_  const struct VFSStorageParameters* in,
    _Out_ struct ctt_fs_setup_params*        out)
{
    ctt_fs_setup_params_init(out);
    switch (in->StorageType) {
        case VFSSTORAGE_TYPE_DEVICE: {
            ctt_fs_setup_params_storage_set_fs_storage_device(out, &(struct ctt_fs_storage_device) {
                .device_id = in->Storage.Device.DeviceID,
                .driver_id = in->Storage.Device.DriverID
            });
        } break;
        case VFSSTORAGE_TYPE_FILE: {
            ctt_fs_setup_params_storage_set_fs_storage_file(out, &(struct ctt_fs_storage_file) {
                .id = in->Storage.File.HandleID
            });
        } break;
        default: break;
    }
    out->flags  = in->Flags;
    out->sector = in->SectorStart.QuadPart;
}

static inline void
from_fsstat(
    _In_  const struct ctt_fsstat* in,
    _Out_ struct VFSStatFS*        out)
{
    out->Label             = mstr_new_u8(in->label);
    out->BlockSize         = in->block_size;
    out->BlocksPerSegment  = in->blocks_per_segment;
    out->MaxFilenameLength = in->max_filename_length;
    out->SegmentsFree      = in->segments_free;
    out->SegmentsTotal     = in->segments_total;
}

static inline void
to_fsstat(
    _In_  const struct VFSStatFS* in,
    _Out_ struct ctt_fsstat*      out)
{
    out->label               = mstr_u8(in->Label);
    out->block_size          = in->BlockSize;
    out->blocks_per_segment  = in->BlocksPerSegment;
    out->max_filename_length = in->MaxFilenameLength;
    out->segments_free       = in->SegmentsFree;
    out->segments_total      = in->SegmentsTotal;
}

#endif //!__DDK_FS_CONVERT_H__
