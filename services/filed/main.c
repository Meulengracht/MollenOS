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

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <vfs/filesystem.h>
#include <vfs/interface.h>
#include <vfs/scope.h>
#include <vfs/shutdown.h>
#include <vfs/storage.h>
#include <vfs/vfs.h>
#include <stdlib.h>

#include <sys_file_service_server.h>
#include <sys_mount_service_server.h>
#include <sys_storage_service_server.h>

void ServiceInitialize(
        _In_ struct ServiceStartupOptions* startupOptions)
{
    oserr_t oserr;

    // Initialize subsystems
    oserr = VFSNodeHandleStartup();
    if (oserr != OS_EOK) {
        ERROR("VFSNodeHandleStartup failed: %u", oserr);
        exit(-1);
    }
    VFSStorageStartup();
    VFSFileMountsStartup();
    VFSFileSystemStartup();
    VFSScopeStartup();
    VFSShutdownStartup();

    oserr = VFSInterfaceStartup();
    if (oserr != OS_EOK) {
        ERROR("VFSInterfaceStartup failed to startup: %u", oserr);
        exit(-1);
    }

    // Register supported interfaces
    gracht_server_register_protocol(startupOptions->Server, &sys_file_server_protocol);
    gracht_server_register_protocol(startupOptions->Server, &sys_mount_server_protocol);
    gracht_server_register_protocol(startupOptions->Server, &sys_storage_server_protocol);
}
