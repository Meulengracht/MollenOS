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
 * Interface Configuration Application
 * - "ifconfig" prints every network interface with its state, its address, its
 *   router, its DNS servers and the time left of its lease.
 * - The tool asks the network service (netd) for one interface at a time
 *   (protocols/netconfig.gr). It changes nothing.
 * - It exits with 0 when netd answered, also when there is no interface, with 1
 *   when netd did not, and with 2 for wrong arguments.
 */

#include <errno.h>
#include <gracht/client.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/mollenos.h>
#include <os/services/lookup.h>
#include <stdio.h>
#include <string.h>

#include <sys_netconfig_service_client.h>

#include "format.h"

// How long the tool waits for netd to be there, in milliseconds.
#define __NETD_WAIT_MS 2000

// How long the tool waits for one answer of netd, in milliseconds. netd gives up
// on a query after 5 seconds and answers with the error, so this must be longer.
#define __NETD_ANSWER_MS 6000

static void
__PrintUsage(void)
{
    printf("usage: ifconfig [-h]\n");
    printf("  prints the network interfaces and how they are configured\n");
}

// Waits until the answer of netd can be read. Returns OS_ETIMEOUT when no answer
// came in time. After any error the request is given up, and a late answer is
// dropped.
static oserr_t
__AwaitNetd(
    _In_ struct gracht_message_context* context)
{
    oserr_t oserr;
    int     status;

    // With the flags 0 this call reads the answer itself. The start-up code has a
    // job that reads the messages of the client too. It steps aside while this
    // call has the client.
    status = gracht_client_await_timeout(GetGrachtClient(), context, 0, __NETD_ANSWER_MS);
    if (status != 0 && errno == ETIMEDOUT) {
        oserr = OS_ETIMEOUT;
    } else if (status != 0) {
        printf("ifconfig: waiting for the network service failed: errno %i\n", errno);
        oserr = OS_EUNKNOWN;
    } else {
        status = gracht_client_get_status(GetGrachtClient(), context);
        if (status == GRACHT_MESSAGE_COMPLETED) {
            return OS_EOK;
        }
        printf("ifconfig: the request to the network service failed: status %i\n", status);
        oserr = OS_EUNKNOWN;
    }

    status = gracht_client_abandon(GetGrachtClient(), context);
    if (status != 0) {
        printf("ifconfig: giving up request %u failed: errno %i\n", context->message_id, errno);
    }
    return oserr;
}

// Asks netd for the first interface after an id. On OS_EOK the caller frees
// info with sys_netif_info_destroy.
static oserr_t
__AskNetd(
    _In_  uint32_t               after,
    _Out_ struct sys_netif_info* info)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetNet());
    oserr_t                  result;
    oserr_t                  oserr;
    int                      status;

    status = sys_netconfig_get_interface(GetGrachtClient(), &msg.base, after);
    if (status != 0) {
        printf("ifconfig: the request could not be sent: %i\n", status);
        return OS_ECONNABORTED;
    }

    oserr = __AwaitNetd(&msg.base);
    if (oserr != OS_EOK) {
        return oserr;
    }

    memset(info, 0, sizeof(*info));
    status = sys_netconfig_get_interface_result(GetGrachtClient(), &msg.base, &result, info);
    if (status != 0) {
        printf("ifconfig: the answer of the network service could not be read: %i\n", status);
        return OS_EPROTOCOL;
    }
    if (result != OS_EOK) {
        sys_netif_info_destroy(info);
    }
    return result;
}

// Prints the interfaces in the order of their ids. The walk ends when netd has
// no higher id, which is reported as OS_EOK. countOut receives how many
// interfaces were printed.
static oserr_t
__PrintInterfaces(
    _Out_ uint32_t* countOut)
{
    struct sys_netif_info info;
    char                  text[IFCONFIG_TEXT_SIZE];
    uint32_t              after = 0;
    uint32_t              id;
    oserr_t               oserr;
    int                   status;

    *countOut = 0;
    for (;;) {
        oserr = __AskNetd(after, &info);
        if (oserr == OS_ENOENT) {
            return OS_EOK;
        }
        if (oserr != OS_EOK) {
            return oserr;
        }

        id = info.id;
        status = IfconfigFormatInterface(&info, text, sizeof(text));
        sys_netif_info_destroy(&info);
        printf("%s%s", *countOut == 0 ? "" : "\n", text);
        if (status != 0) {
            printf("\nifconfig: the text of interface %u was cut off\n", id);
        }
        (*countOut)++;

        // The ids must grow, or the walk would never end.
        if (id <= after) {
            printf("ifconfig: the network service returned interface %u after %u\n", id, after);
            return OS_EPROTOCOL;
        }
        after = id;
    }
}

int main(int argc, char** argv)
{
    uint32_t count;
    oserr_t  oserr;

    if (argc == 2 && strcmp(argv[1], "-h") == 0) {
        __PrintUsage();
        return 0;
    } else if (argc != 1) {
        __PrintUsage();
        return 2;
    }

    oserr = OSServiceWaitForNet(__NETD_WAIT_MS);
    if (oserr != OS_EOK) {
        printf("ifconfig: the network service did not answer: %u\n", oserr);
        return 1;
    }

    oserr = __PrintInterfaces(&count);
    if (oserr == OS_ENOTSUPPORTED) {
        printf("ifconfig: the network service runs without its packet stack and has no interfaces\n");
        return 1;
    }
    if (oserr == OS_ETIMEOUT) {
        printf("ifconfig: the network service did not answer in time\n");
        return 1;
    }
    if (oserr != OS_EOK) {
        (void)OsErrToErrNo(oserr);
        printf("ifconfig: reading the interfaces failed: %u (%s)\n", oserr, strerror(errno));
        return 1;
    }
    if (count == 0) {
        printf("ifconfig: there are no network interfaces\n");
    }
    return 0;
}
