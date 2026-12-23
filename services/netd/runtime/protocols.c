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
// apart follow the usual practice for ARP. A learned address is used for a
// minute, and then the next packet that uses it has it checked. It is forgotten
// when no packet uses it in the ten minutes after that. An address that did not
// answer may be asked for again after three seconds.
static const NetArpConfig_t g_arpConfig = {
    .MaxNeighbors = 64,
    .MaxRequests = 3,
    .RetryNanoseconds = NET_NANOSECONDS_PER_SECOND,
    .ReachableNanoseconds = 60 * NET_NANOSECONDS_PER_SECOND,
    .StaleNanoseconds = 600 * NET_NANOSECONDS_PER_SECOND,
    .UnreachableNanoseconds = 3 * NET_NANOSECONDS_PER_SECOND
};

// Echo replies and errors get a time to live of 64, the value that the
// assigned numbers of the Internet recommend. At most 100 errors leave per
// second, with bursts of up to 10.
static const NetIcmpConfig_t g_icmpConfig = {
    .HopLimit = 64,
    .ErrorsPerSecond = 100,
    .ErrorBurst = 10
};

// UDP has room for 65 sockets: the 64 of the Internet socket layer below and one
// for interface configuration (DHCP). A closed UDP socket gives its record back
// at once, so neither the layer nor ifconfig finds UDP without one. The
// datagrams get a time to live of 64. Ephemeral ports come from the IANA range
// using the stack's random service.
static const NetUdpConfig_t g_udpConfig = {
    .MaxSockets = 65,
    .EphemeralFirst = NET_PORT_EPHEMERAL_FIRST,
    .EphemeralLast = NET_PORT_EPHEMERAL_LAST,
    .HopLimit = 64
};

// TCP has room for 96 records: one for each of the 64 sockets of the Internet
// socket layer below, and 32 for connections whose socket was closed and that
// still send their FIN or wait in TIME-WAIT. Each record keeps one entry of the
// timer queue for as long as it exists (see __MAX_TIMERS in config.c). The
// segments get a time to live of 64. Ephemeral ports come from the same IANA
// range as for UDP. A listener holds at most 16 connections that have not
// finished their handshake.
// The times and retries are those of Linux (docs/tcp-design.md, "Timers"): the
// first retransmission after 1 s, doubled each time up to 120 s and never
// shorter than 200 ms, an acknowledgment delayed at most 40 ms, 6 SYN, 5
// SYN-ACK and 15 data retries, and 60 s in TIME-WAIT and in FIN-WAIT-2 without
// a socket. An incoming connection that the layer does not take within 10 s is
// dropped. The first congestion window is 10 segments (RFC 6928). At most 100
// resets and challenge acknowledgments leave per second, with bursts of up to
// 10, as for the ICMP errors. One connection has at most 4 data segments on
// their way, below the 6 data frames the bridge takes from TCP for one
// interface. A connection whose handshake gave no round trip sample starts
// with a retransmission time of 3 s (RFC 6298 section 5.7), and a peer cannot
// make TCP send segments of less than 48 bytes, both as in Linux. tcp.h
// explains each field.
static const NetTcpConfig_t g_tcpConfig = {
    .MaxSockets = 96,
    .MaxSegmentsPerConnection = 4,
    .EphemeralFirst = NET_PORT_EPHEMERAL_FIRST,
    .EphemeralLast = NET_PORT_EPHEMERAL_LAST,
    .HopLimit = 64,
    .MaxBacklog = 16,
    .RetransmitFirstNanoseconds = NET_NANOSECONDS_PER_SECOND,
    .RetransmitMinNanoseconds = 200 * (NET_NANOSECONDS_PER_SECOND / 1000),
    .RetransmitMaxNanoseconds = 120 * NET_NANOSECONDS_PER_SECOND,
    .RetransmitFallbackNanoseconds = 3 * NET_NANOSECONDS_PER_SECOND,
    .DelayedAckNanoseconds = 40 * (NET_NANOSECONDS_PER_SECOND / 1000),
    .SynRetries = 6,
    .SynAckRetries = 5,
    .DataRetries = 15,
    .TimeWaitNanoseconds = 60 * NET_NANOSECONDS_PER_SECOND,
    .FinWait2Nanoseconds = 60 * NET_NANOSECONDS_PER_SECOND,
    .IncomingNanoseconds = 10 * NET_NANOSECONDS_PER_SECOND,
    .InitialWindowSegments = 10,
    .MinSendMss = 48,
    .RepliesPerSecond = 100,
    .ReplyBurst = 10
};

// The Internet socket layer has room for 64 sockets. A socket has at most 16
// datagrams under way. Datagrams that wait for silent neighbors count as well,
// for up to 3 seconds, and each neighbor holds at most 4. A server can therefore
// answer at least 3 silent clients and still reach the others. The worker reads
// at most 4 datagrams of one socket before it serves the next one.
static const NetInetConfig_t g_inetConfig = {
    .MaxSockets = 64,
    .SendsPerSocket = 16,
    .SendBudget = 4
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

    oserr = NetTcpAdd(&services, modules.Ipv4, &g_tcpConfig, &modules.Tcp);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Add the Internet socket layer after TCP, so TCP quiesces first and calls
    // nothing of the closing sockets that the layer then gives up.
    oserr = NetInetAdd(&services, modules.Udp, modules.Tcp, &g_inetConfig, &modules.Inet);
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
