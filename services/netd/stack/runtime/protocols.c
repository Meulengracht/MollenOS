/**
 * Copyright, Philip Meulengracht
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
 * The protocol modules of the stack and their limits. See protocols.h.
 */

#include "protocols.h"
#include <ddk/utils.h>
#include <string.h>

// Limits of the neighbor cache (see NetArpConfig_t). Three requests one second
// apart follow the usual practice for ARP. A learned address is asked for
// again after a minute, and an address that did not answer after three seconds.
static const NetArpConfig_t g_arpConfig = {
    .MaxNeighbors = 64,
    .MaxRequests = 3,
    .RetryNanoseconds = 1000000000ULL,
    .ReachableNanoseconds = 60000000000ULL,
    .UnreachableNanoseconds = 3000000000ULL
};

// Echo replies get a time to live of 64, the value that the assigned numbers
// of the Internet recommend. They are charged to account 1 of the output
// engine. Its limit (MaxPerAccount) is the most replies that can wait at the
// same time.
static const NetIcmpConfig_t g_icmpConfig = {
    .HopLimit = 64,
    .Account = 1
};

oserr_t
NetProtocolsAdd(
    _In_  NetCore_t*            core,
    _Out_ NetProtocolModules_t* modulesOut)
{
    NetModuleServices_t  services;
    NetProtocolModules_t modules;
    oserr_t              oserr;

    if (core == NULL) {
        return OS_EINVALPARAMS;
    }
    
    memset(&modules, 0, sizeof(modules));
    NetCoreGetServices(core, &services);

    // The modules log why they could not be added.
    oserr = NetArpAdd(&services, &g_arpConfig, &modules.Arp);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetIpv4Add(&services, &modules.Ipv4);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetIcmpAdd(&services, modules.Ipv4, &g_icmpConfig, &modules.Icmp);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (modulesOut != NULL) {
        *modulesOut = modules;
    }
    return OS_EOK;
}
