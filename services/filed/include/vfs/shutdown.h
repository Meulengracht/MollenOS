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
 * filed's part of a system shutdown (sys_file shutdown). See
 * docs/system-shutdown-design.md, step 1.
 */

#ifndef __VFS_SHUTDOWN_H__
#define __VFS_SHUTDOWN_H__

#include <gracht/types.h>
#include <os/osdefs.h>

// Where filed stands in a shutdown. It only moves forward.
enum VFSShutdownState {
    // filed takes new mounts and new disks.
    VFSShutdownNone,
    // A shutdown request unmounts the filesystems. New mounts and new disks
    // are refused.
    VFSShutdownRunning,
    // Every filesystem was unmounted. New mounts and new disks stay refused.
    VFSShutdownDone
};

// What a shutdown refused, for VFSShutdownLogRefusal.
enum VFSShutdownRefusal {
    VFSShutdownRefusedMount,
    VFSShutdownRefusedDisk
};

/**
 * @brief Initializes the shutdown state. Called once when filed starts.
 */
extern void VFSShutdownStartup(void);

/**
 * @brief Reads where filed stands in a shutdown.
 */
extern enum VFSShutdownState
VFSShutdownGetState(void);

/**
 * @brief Logs that a new mount or a new disk was refused because of the
 * shutdown. The first refusal of each kind is logged as a warning, later
 * ones as a trace, so a client that keeps trying does not fill the log.
 * @param what What was refused.
 */
extern void
VFSShutdownLogRefusal(
    _In_ enum VFSShutdownRefusal what);

/**
 * @brief Handles a sys_file shutdown request. The caller must hold the
 * POWER_CONTROL capability. The first request unmounts every filesystem with
 * a normal unmount: the file-backed mounts first, then the filesystems of
 * every disk. A filesystem that fails is logged, and the others are still
 * unmounted.
 * @param caller The kernel credentials of the request.
 * @return OS_EOK when every filesystem is unmounted, or when an earlier
 *         shutdown finished. OS_EBUSY while one runs. OS_EPERMISSIONS for a
 *         caller without the capability. Otherwise the first error of a
 *         filesystem.
 */
extern oserr_t
VFSShutdown(
    _In_ const struct gracht_security_context* caller);

#endif //!__VFS_SHUTDOWN_H__
