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
 * Shutdown Application
 * - "shutdown" turns the machine off, "shutdown -r" resets it.
 * - The tool asks the power service (powerd), which unmounts the
 *   filesystems, stops the drivers and then makes the power system call.
 *   The tool holds no power capability itself.
 * - A shutdown that works never returns. powerd only answers when it
 *   refuses, and the tool then prints the error and exits with 1.
 */

#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_gracht.h>
#include <internal/_utils.h>
#include <os/mollenos.h>
#include <os/services/lookup.h>
#include <stdio.h>
#include <string.h>

#include <sys_power_service_client.h>

// How long the tool waits for powerd to be there, in milliseconds.
#define __POWERD_WAIT_MS 2000

static void
__PrintUsage(void)
{
    printf("usage: shutdown [-r]\n");
    printf("  turns the machine off, or resets it with -r\n");
}

static oserr_t
__AskPowerd(
    _In_ enum sys_shutdown_kind kind)
{
    struct vali_link_message msg;
    oserr_t                  result;
    oserr_t                  oserr;
    int                      status;

    oserr = OSServiceWaitForPower(__POWERD_WAIT_MS);
    if (oserr != OS_EOK) {
        printf("shutdown: the power service did not answer: %u\n", oserr);
        return oserr;
    }

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetPower());
    status = sys_power_shutdown(GetGrachtClient(), &msg.base, kind);
    if (status != 0) {
        printf("shutdown: the request could not be sent: %i\n", status);
        return OS_ECONNABORTED;
    }

    // powerd answers only when it refuses. Otherwise the machine goes off or
    // resets while the tool waits here.
    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        printf("shutdown: waiting for the power service failed: %u\n", oserr);
        return oserr;
    }

    status = sys_power_shutdown_result(GetGrachtClient(), &msg.base, &result);
    if (status != 0) {
        printf("shutdown: the answer of the power service could not be read: %i\n", status);
        return OS_EPROTOCOL;
    }
    return result;
}

int main(int argc, char** argv)
{
    enum sys_shutdown_kind kind = SYS_SHUTDOWN_KIND_POWER_OFF;
    oserr_t                oserr;

    if (argc == 2 && strcmp(argv[1], "-r") == 0) {
        kind = SYS_SHUTDOWN_KIND_REBOOT;
    } else if (argc != 1) {
        __PrintUsage();
        return 2;
    }

    oserr = __AskPowerd(kind);
    (void)OsErrToErrNo(oserr);
    printf("shutdown: the %s was refused: %u (%s)\n", kind == SYS_SHUTDOWN_KIND_REBOOT ? "reboot" : "power-off",
           oserr, strerror(errno));
    return 1;
}
