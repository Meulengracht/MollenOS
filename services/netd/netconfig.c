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
 * The network configuration service (protocols/netconfig.gr). It answers one
 * request with one interface. Each request runs on a job of its own, which
 * waits for the stack worker in NetworkRuntimeNextInterface. The worker itself
 * sends no messages.
 */

#include <ddk/utils.h>
#include <string.h>

#include <sys_netconfig_service_server.h>

#include "runtime/runtime.h"

// The value of lease_seconds for a lease without an end.
#define __LEASE_WITHOUT_END UINT32_MAX

#define __NANOSECONDS_PER_SECOND 1000000000ULL

// The interface id of the contract is the zone of the interface.
_Static_assert(sizeof(((struct sys_netif_info*)0)->id) == sizeof(((NetInterface_t*)0)->ZoneId),
               "the id of the contract must hold a zone");

// Converts an address. The bytes are not copied, so the result is valid for as
// long as address is.
static struct sys_netif_address
__ToContractAddress(
    _In_ NetAddress_t* address)
{
    struct sys_netif_address result = { .family = SYS_NETIF_FAMILY_UNSET };

    if (address->Family == NET_FAMILY_IPV4) {
        result.family = SYS_NETIF_FAMILY_IPV4;
        result.data = address->Bytes;
        result.data_count = NET_IPV4_SIZE;
    } else if (address->Family == NET_FAMILY_IPV6) {
        result.family = SYS_NETIF_FAMILY_IPV6;
        result.data = address->Bytes;
        result.data_count = NET_IPV6_SIZE;
    }
    return result;
}

static enum sys_netif_adapter
__ToContractAdapter(
    _In_ const NetInterfaceBinding_t* binding)
{
    if (binding->InstanceId == 0) {
        return SYS_NETIF_ADAPTER_ABSENT;
    }

    switch (binding->AdapterState) {
        case NET_INTERFACE_ADAPTER_RUNNING:
            return SYS_NETIF_ADAPTER_RUNNING;
        case NET_INTERFACE_ADAPTER_STOPPED:
            return SYS_NETIF_ADAPTER_STOPPED;
        case NET_INTERFACE_ADAPTER_FAILED:
            return SYS_NETIF_ADAPTER_FAILED;
        default:
            return SYS_NETIF_ADAPTER_UNAVAILABLE;
    }
}

static enum sys_netif_dhcp
__ToContractDhcp(
    _In_ enum NetDhcpState state)
{
    switch (state) {
        case NET_DHCP_STATE_SELECTING:
        case NET_DHCP_STATE_REQUESTING:
            return SYS_NETIF_DHCP_SEARCHING;
        case NET_DHCP_STATE_BOUND:
            return SYS_NETIF_DHCP_BOUND;
        case NET_DHCP_STATE_RENEWING:
        case NET_DHCP_STATE_REBINDING:
            return SYS_NETIF_DHCP_RENEWING;
        case NET_DHCP_STATE_REBOOTING:
            return SYS_NETIF_DHCP_CHECKING;
        default:
            return SYS_NETIF_DHCP_IDLE;
    }
}

// Counts the whole seconds until a lease ends. 0 is a lease that has ended.
static uint32_t
__LeaseSeconds(
    _In_ const NetDhcpLease_t* lease,
    _In_ uint64_t              now)
{
    uint64_t seconds;

    if (lease->ExpiresAt == NET_DHCP_TIME_NONE) {
        return __LEASE_WITHOUT_END;
    }
    if (lease->ExpiresAt <= now) {
        return 0;
    }

    // A lease with an end must never look like one without.
    seconds = (lease->ExpiresAt - now) / __NANOSECONDS_PER_SECOND;
    return seconds < __LEASE_WITHOUT_END ? (uint32_t)seconds : __LEASE_WITHOUT_END - 1;
}

// Fills in the members that come from the lease. An interface without a lease
// has a zero address family, and its members stay zero: no address, no router,
// no DNS servers and 0 lease seconds.
static void
__FillLease(
    _In_    NetworkInterfaceInfo_t*   info,
    _InOut_ struct sys_netif_info*    out,
    _Out_   struct sys_netif_address* dnsServers)
{
    NetDhcpLease_t* lease = &info->Config.Dhcp.Lease;
    uint32_t        i;

    if (lease->Address.Family == NET_FAMILY_NONE) {
        return;
    }

    out->address = __ToContractAddress(&lease->Address);
    out->prefix_length = lease->PrefixLength;
    out->router = __ToContractAddress(&lease->Router);
    for (i = 0; i < lease->DnsServerCount && i < NET_DHCP_MAX_DNS_SERVERS; i++) {
        dnsServers[i] = __ToContractAddress(&lease->DnsServers[i]);
    }
    out->dns_servers = dnsServers;
    out->dns_servers_count = i;
    out->lease_seconds = __LeaseSeconds(lease, info->Time);
}

// Converts an interface to the structure of the contract. The arrays of the
// result point into info and dnsServers, which must stay valid until the answer
// is sent. dnsServers has room for NET_DHCP_MAX_DNS_SERVERS entries.
static void
__ToContractInfo(
    _In_  NetworkInterfaceInfo_t*   info,
    _Out_ struct sys_netif_info*    out,
    _Out_ struct sys_netif_address* dnsServers)
{
    NetInterface_t* entry = &info->Interface;

    // ifconfig only lists Ethernet interfaces, so there is one kind.
    out->id = entry->ZoneId;
    out->device = entry->Config.Device;
    out->port = entry->Config.Port;
    out->kind = SYS_NETIF_KIND_ETHERNET;
    out->mac = entry->Config.Mac;
    out->mac_count = NET_MAC_SIZE;
    out->mtu = entry->Config.Mtu;
    out->admin_up = entry->AdminUp;
    out->adapter = __ToContractAdapter(&entry->Binding);
    out->link = entry->Binding.CarrierUp ? SYS_NETIF_LINK_UP : SYS_NETIF_LINK_DOWN;
    if (info->Config.Mode == NET_IFCONFIG_MODE_DHCP) {
        out->mode = SYS_NETIF_MODE_DHCP;
        out->dhcp = __ToContractDhcp(info->Config.Dhcp.State);
        __FillLease(info, out, dnsServers);
    }
}

// Every value of after is valid. A walk ends with OS_ENOENT, and a netd without
// its packet stack answers OS_ENOTSUPPORTED. NetworkRuntimeNextInterface
// returns both, and has logged every other error.
void
sys_netconfig_get_interface_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint32_t         after)
{
    NetworkInterfaceInfo_t   info;
    struct sys_netif_address dnsServers[NET_DHCP_MAX_DNS_SERVERS];
    struct sys_netif_info    out;
    oserr_t                  oserr;
    int                      status;

    memset(&out, 0, sizeof(out));
    oserr = NetworkRuntimeNextInterface(after, &info);
    if (oserr == OS_EOK) {
        __ToContractInfo(&info, &out, dnsServers);
    }

    status = sys_netconfig_get_interface_response(message, oserr, &out);
    if (status != 0) {
        ERROR("[netd] answering the query after interface %u failed: %i", after, status);
    }
}
