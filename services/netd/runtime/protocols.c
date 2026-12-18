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
    .RetryNanoseconds = NET_NANOSECONDS_PER_SECOND,
    .ReachableNanoseconds = 60 * NET_NANOSECONDS_PER_SECOND,
    .UnreachableNanoseconds = 3 * NET_NANOSECONDS_PER_SECOND
};

// Echo replies and errors get a time to live of 64, the value that the
// assigned numbers of the Internet recommend. They are charged to account 1 of
// the output engine. Its limit (MaxPerAccount) is the most of them that can
// wait at the same time. At most 100 errors leave per second, with bursts of
// up to 10.
static const NetIcmpConfig_t g_icmpConfig = {
    .HopLimit = 64,
    .Account = 1,
    .ErrorsPerSecond = 100,
    .ErrorBurst = 10
};

// UDP has room for 81 sockets: the 64 of the Internet socket layer below, one
// for interface configuration (DHCP), and 16 more for closed sockets whose
// datagrams the output engine still holds, since a closed UDP socket keeps its
// record until its last datagram ends. So neither the layer nor ifconfig finds
// UDP without a socket record. At most 16 datagrams wait in the output engine,
// which is the limit of one account there (MaxPerAccount), so a datagram is
// never refused for want of a send record while the engine would take it. The
// datagrams are charged to account 2 and get a time to live of 64. Ephemeral
// ports come from the IANA range using the stack's random service.
static const NetUdpConfig_t g_udpConfig = {
    .MaxSockets = 81,
    .MaxSends = 16,
    .EphemeralFirst = NET_PORT_EPHEMERAL_FIRST,
    .EphemeralLast = NET_PORT_EPHEMERAL_LAST,
    .Account = 2,
    .HopLimit = 64
};

// The Internet socket layer has room for 64 sockets. A socket has at most 4 of
// the 16 datagrams UDP holds, so at least four sockets can send at once, and
// the worker reads at most 4 datagrams of one socket before it serves the next
// one.
static const NetInetConfig_t g_inetConfig = {
    .MaxSockets = 64,
    .SendsPerSocket = 4,
    .SendBudget = 4
};

// Each Internet socket holds one endpoint and allows one pending bind or
// connect at a time, so the operation engine matches the socket and client
// limits.
static const NetOpConfig_t g_opConfig = {
    .MaxOperations = 64,
    .MaxEndpoints = 64,
    .MaxClients = 64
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

    oserr = NetUdpAdd(&services, modules.Ipv4, modules.Icmp, &g_udpConfig, &modules.Udp);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Add the operation engine before inet so the engine quiesces first during
    // shutdown and its Released hook frees inet socket records.
    oserr = NetOpAdd(&services, &g_opConfig, &modules.Operations);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetInetAdd(&services, modules.Udp, modules.Operations, &g_inetConfig, &modules.Inet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Add the control module last. Modules quiesce in the order they were
    // added, so UDP refuses new sockets before the user of the control module
    // closes its own sockets in its Quiesce hook.
    oserr = NetControlAdd(&services, &modules.Control);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (modulesOut != NULL) {
        *modulesOut = modules;
    }
    return OS_EOK;
}
