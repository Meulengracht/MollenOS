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
 * filed's part of a system shutdown (sys_file shutdown). The power service
 * asks for it before the drivers stop and the machine is turned off, see
 * docs/system-shutdown-design.md, step 1.
 */

#define __TRACE

#include <ddk/service-caller.h>
#include <ddk/utils.h>
#include <os/types/capabilities.h>
#include <os/usched/mutex.h>
#include <vfs/shutdown.h>
#include <vfs/storage.h>

static struct usched_mtx     g_shutdownLock;
static enum VFSShutdownState g_shutdownState = VFSShutdownNone;
// How many mounts and disks were refused, so only the first of each kind is
// logged as a warning.
static unsigned int          g_refusedMounts;
static unsigned int          g_refusedDisks;

void
VFSShutdownStartup(void)
{
    usched_mtx_init(&g_shutdownLock, USCHED_MUTEX_PLAIN);
}

enum VFSShutdownState
VFSShutdownGetState(void)
{
    enum VFSShutdownState state;

    usched_mtx_lock(&g_shutdownLock);
    state = g_shutdownState;
    usched_mtx_unlock(&g_shutdownLock);
    return state;
}

void
VFSShutdownLogRefusal(
        _In_ enum VFSShutdownRefusal what)
{
    const char*  name = what == VFSShutdownRefusedMount ? "mount" : "disk";
    unsigned int refused;

    usched_mtx_lock(&g_shutdownLock);
    refused = what == VFSShutdownRefusedMount ? ++g_refusedMounts : ++g_refusedDisks;
    usched_mtx_unlock(&g_shutdownLock);
    if (refused == 1) {
        WARNING("VFSShutdown refused a new %s, filed is shutting down", name);
    } else {
        TRACE("VFSShutdown refused new %s number %u", name, refused);
    }
}

oserr_t
VFSShutdown(
        _In_ const struct gracht_security_context* caller)
{
    oserr_t firstError;
    oserr_t oserr;

    if (!ServiceCallerHasCapabilities(caller, CAPABILITY_POWER_CONTROL)) {
        WARNING("VFSShutdown refused a caller without the power-control capability");
        return OS_EPERMISSIONS;
    }

    // Only the first request runs the shutdown. From here on, new mounts and
    // new disks are refused.
    usched_mtx_lock(&g_shutdownLock);
    if (g_shutdownState == VFSShutdownRunning) {
        usched_mtx_unlock(&g_shutdownLock);
        return OS_EBUSY;
    }
    if (g_shutdownState == VFSShutdownDone) {
        usched_mtx_unlock(&g_shutdownLock);
        return OS_EOK;
    }
    g_shutdownState = VFSShutdownRunning;
    usched_mtx_unlock(&g_shutdownLock);
    WARNING("VFSShutdown unmounting every filesystem");

    // The file-backed mounts sit on the filesystems of the disks, so they go
    // first. A failure is logged where it happens, and the rest go on.
    firstError = VFSFileMountsShutdown();
    oserr = VFSStorageShutdown();
    if (firstError == OS_EOK) {
        firstError = oserr;
    }

    usched_mtx_lock(&g_shutdownLock);
    g_shutdownState = VFSShutdownDone;
    usched_mtx_unlock(&g_shutdownLock);
    WARNING("VFSShutdown every filesystem is unmounted: %u", firstError);
    return firstError;
}
