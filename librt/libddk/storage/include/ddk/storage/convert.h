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
 * Conversions between DDK storage types and the structures of the gracht
 * storage and file protocols.
 */

#ifndef __DDK_STORAGE_CONVERT_H__
#define __DDK_STORAGE_CONVERT_H__

#include <ddk/storage/storage.h>
#include <string.h>
#include <sys_storage_service.h>

static inline void
from_sys_disk_descriptor_ddk(
    _In_  const struct sys_disk_descriptor* in,
    _Out_ StorageDescriptor_t*              out)
{
    size_t serialLen = strnlen(in->serial, sizeof(out->Serial) - 1);
    size_t modelLen  = strnlen(in->model, sizeof(out->Model) - 1);

    out->DeviceID           = in->device_id;
    out->DriverID           = in->driver_id;
    out->Flags              = (unsigned int)in->flags;
    out->SectorSize         = in->geometry.sector_size;
    out->SectorCount        = in->geometry.sectors_total;
    out->LUNCount           = in->geometry.lun_count;
    out->SectorsPerCylinder = in->geometry.sectors_per_cylinder;

    memcpy(&out->Serial[0], in->serial, serialLen);
    out->Serial[serialLen] = 0;
    memcpy(&out->Model[0], in->model, modelLen);
    out->Model[modelLen] = 0;
}

static inline void
to_sys_disk_descriptor_ddk(
    _In_  StorageDescriptor_t*        in,
    _Out_ struct sys_disk_descriptor* out)
{
    out->device_id                     = in->DeviceID;
    out->driver_id                     = in->DriverID;
    out->flags                         = (enum sys_storage_flags)in->Flags;
    out->geometry.sector_size          = in->SectorSize;
    out->geometry.sectors_total        = in->SectorCount;
    out->geometry.lun_count            = in->LUNCount;
    out->geometry.sectors_per_cylinder = in->SectorsPerCylinder;
    out->serial                        = &in->Serial[0];
    out->model                         = &in->Model[0];
}

#endif //!__DDK_STORAGE_CONVERT_H__
