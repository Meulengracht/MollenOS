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
 *
 * The system shutdown that powerd runs. The order is the one of
 * docs/system-shutdown-design.md: filed flushes and unmounts every
 * filesystem while all drivers still run, then deviced stops the drivers,
 * then the kernel stops the other cores and turns the machine off or resets
 * it. filed and deviced only accept the request from a caller with the
 * POWER_CONTROL capability, which only powerd has.
 */

#include <ddk/system/power.h>
#include <ddk/service/request_wait.h>
#include <os/syslog.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <os/usched/mutex.h>

#include "shutdown.h"

#include <sys_device_service_client.h>
#include <sys_file_service_client.h>
#include <sys_power_service.h>

static struct usched_mtx        g_shutdownLock;
static enum PowerShutdownState  g_shutdownState = PowerShutdownIdle;

void
PowerShutdownInitialize(void)
{
    usched_mtx_init(&g_shutdownLock, USCHED_MUTEX_PLAIN);
}

// The kinds of sys_shutdown_kind as the kernel takes them. 0 is no kind.
static enum OSSystemPowerKind
__PowerKind(
    _In_ unsigned int kind)
{
    switch (kind) {
        case SYS_SHUTDOWN_KIND_POWER_OFF: return OSSYSTEMPOWER_OFF;
        case SYS_SHUTDOWN_KIND_REBOOT:    return OSSYSTEMPOWER_REBOOT;
        default:                          return (enum OSSystemPowerKind)0;
    }
}

static const char*
__KindName(
    _In_ enum OSSystemPowerKind kind)
{
    return kind == OSSYSTEMPOWER_OFF ? "power-off" : "reboot";
}

// Waits for the answer of a step until its time limit has passed. A request
// that could not be sent has no answer to wait for.
static oserr_t
__AwaitStep(
    _In_ int                            sent,
    _In_ struct gracht_message_context* context,
    _In_ const char*                    step,
    _In_ uint32_t                       limitMs)
{
    struct timespec deadline;

    if (sent != 0) {
        ERROR("powerd: the %s request could not be sent (%i)", step, sent);
        return OS_ECONNABORTED;
    }

    // RequestWait takes a time on the monotonic clock.
    if (timespec_get(&deadline, TIME_MONOTONIC) != TIME_MONOTONIC) {
        ERROR("powerd: the %s step could not read the clock", step);
        RequestAbandon(context, step);
        return OS_EUNKNOWN;
    }
    deadline.tv_sec += limitMs / 1000U;
    deadline.tv_nsec += (long)(limitMs % 1000U) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }
    return RequestWait(context, step, &deadline, POWERD_POLL_MS);
}

// Step 1: filed unmounts every filesystem.
static oserr_t
__ShutdownFiled(void)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    oserr_t                  result;
    oserr_t                  oserr;
    int                      status;

    status = sys_file_shutdown(GetGrachtClient(), &msg.base);
    oserr = __AwaitStep(status, &msg.base, "filed shutdown", POWERD_FILED_LIMIT_MS);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_file_shutdown_result(GetGrachtClient(), &msg.base, &result);
    if (status != 0) {
        ERROR("powerd: the answer of filed could not be decoded (%i)", status);
        return OS_EPROTOCOL;
    }
    return result;
}

// Step 2: deviced stops every driver. It gets the kind, so that for a
// power-off it can run the firmware's _PTS method after the last driver.
static oserr_t
__ShutdownDeviced(
    _In_ enum OSSystemPowerKind kind)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    oserr_t                  result;
    oserr_t                  oserr;
    int                      status;

    status = sys_device_shutdown(GetGrachtClient(), &msg.base, (unsigned int)kind);
    oserr = __AwaitStep(status, &msg.base, "deviced shutdown", POWERD_DEVICED_LIMIT_MS);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_device_shutdown_result(GetGrachtClient(), &msg.base, &result);
    if (status != 0) {
        ERROR("powerd: the answer of deviced could not be decoded (%i)", status);
        return OS_EPROTOCOL;
    }
    return result;
}

oserr_t
PowerShutdown(
    _In_ unsigned int kind,
    _In_ uint64_t     principal)
{
    enum OSSystemPowerKind powerKind;
    oserr_t                oserr;

    powerKind = __PowerKind(kind);
    if (powerKind == 0) {
        WARNING("powerd: refused a shutdown of unknown kind %u", kind);
        return OS_EINVALPARAMS;
    }

    usched_mtx_lock(&g_shutdownLock);
    if (g_shutdownState == PowerShutdownRunning) {
        usched_mtx_unlock(&g_shutdownLock);
        WARNING("powerd: refused a %s, a shutdown is running", __KindName(powerKind));
        return OS_EBUSY;
    }
    g_shutdownState = PowerShutdownRunning;
    usched_mtx_unlock(&g_shutdownLock);

    WARNING("powerd: %s asked by principal 0x%llx", __KindName(powerKind), (unsigned long long)principal);

    // Each step goes on to the next whatever its result, so a stuck service
    // cannot keep the machine on. The steps log the details of a failure.
    oserr = __ShutdownFiled();
    if (oserr != OS_EOK) {
        WARNING("powerd: filed did not unmount every filesystem: %u, going on", oserr);
    } else {
        NOTICE("powerd: filed unmounted every filesystem");
    }

    oserr = __ShutdownDeviced(powerKind);
    if (oserr != OS_EOK) {
        WARNING("powerd: deviced did not stop every driver: %u, going on", oserr);
    } else {
        NOTICE("powerd: deviced stopped every driver");
    }

    NOTICE("powerd: asking the kernel for the %s", __KindName(powerKind));
    oserr = SystemPower(powerKind);

    // The kernel halts when the platform cannot do it, so this is only
    // reached when the kernel refused the call.
    ERROR("powerd: the kernel refused the %s: %u", __KindName(powerKind), oserr);
    usched_mtx_lock(&g_shutdownLock);
    g_shutdownState = PowerShutdownIdle;
    usched_mtx_unlock(&g_shutdownLock);
    return oserr;
}
