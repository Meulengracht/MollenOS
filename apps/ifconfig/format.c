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
 * The text of one interface. See format.h. Values that this tool does not know
 * are printed as "unknown", so a newer netd does not break it.
 */

#include "format.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

// The value of lease_seconds for a lease without an end (netconfig.gr).
#define __LEASE_WITHOUT_END UINT32_MAX

#define __IPV4_BYTES 4
#define __IPV6_BYTES 16

/**
 * @brief The text that is being built. Length is what the whole text needs so
 * far, so it is at least Capacity once something did not fit.
 */
struct __Text {
    char*  Buffer;
    size_t Capacity;
    size_t Length;
};

static void
__Append(
    _InOut_ struct __Text* text,
    _In_    const char*    format,
    ...)
{
    va_list arguments;
    int     written;

    if (text->Length >= text->Capacity) {
        return;
    }

    va_start(arguments, format);
    written = vsnprintf(&text->Buffer[text->Length], text->Capacity - text->Length, format, arguments);
    va_end(arguments);
    if (written < 0) {
        // Count a failed conversion as text that did not fit.
        text->Length = text->Capacity;
        return;
    }
    text->Length += (size_t)written;
}

static const char*
__KindName(
    _In_ enum sys_netif_kind kind)
{
    switch (kind) {
        case SYS_NETIF_KIND_ETHERNET: return "Ethernet";
        default:                      return "unknown";
    }
}

static const char*
__AdapterName(
    _In_ enum sys_netif_adapter adapter)
{
    switch (adapter) {
        case SYS_NETIF_ADAPTER_ABSENT:      return "no adapter";
        case SYS_NETIF_ADAPTER_UNAVAILABLE: return "adapter not started";
        case SYS_NETIF_ADAPTER_RUNNING:     return "adapter running";
        case SYS_NETIF_ADAPTER_STOPPED:     return "adapter stopped";
        case SYS_NETIF_ADAPTER_FAILED:      return "adapter failed";
        default:                            return "adapter unknown";
    }
}

static const char*
__DhcpName(
    _In_ enum sys_netif_dhcp dhcp)
{
    switch (dhcp) {
        case SYS_NETIF_DHCP_IDLE:      return "idle";
        case SYS_NETIF_DHCP_SEARCHING: return "searching";
        case SYS_NETIF_DHCP_BOUND:     return "bound";
        case SYS_NETIF_DHCP_RENEWING:  return "renewing";
        case SYS_NETIF_DHCP_CHECKING:  return "checking the lease";
        default:                       return "unknown";
    }
}

static void
__AppendMac(
    _InOut_ struct __Text*               text,
    _In_    const struct sys_netif_info* info)
{
    uint32_t i;

    for (i = 0; i < info->mac_count; i++) {
        __Append(text, "%s%02x", i == 0 ? "" : ":", info->mac[i]);
    }
    __Append(text, "%s\n", info->mac_count == 0 ? "none" : "");
}

// Appends an address. The byte count comes from the message, so it is checked
// against the family before the bytes are read.
static void
__AppendAddress(
    _InOut_ struct __Text*                  text,
    _In_    const struct sys_netif_address* address)
{
    const uint8_t* bytes = address->data;
    uint32_t       i;

    if (address->family == SYS_NETIF_FAMILY_UNSET) {
        __Append(text, "none");
    } else if (address->family == SYS_NETIF_FAMILY_IPV4 && address->data_count == __IPV4_BYTES) {
        __Append(text, "%u.%u.%u.%u", bytes[0], bytes[1], bytes[2], bytes[3]);
    } else if (address->family == SYS_NETIF_FAMILY_IPV6 && address->data_count == __IPV6_BYTES) {
        for (i = 0; i < __IPV6_BYTES; i += 2) {
            __Append(text, "%s%x", i == 0 ? "" : ":", (unsigned int)((bytes[i] << 8) | bytes[i + 1]));
        }
    } else {
        __Append(text, "unknown");
    }
}

static void
__AppendDnsServers(
    _InOut_ struct __Text*               text,
    _In_    const struct sys_netif_info* info)
{
    uint32_t i;

    __Append(text, "  dns:      ");
    for (i = 0; i < info->dns_servers_count; i++) {
        __Append(text, "%s", i == 0 ? "" : " ");
        __AppendAddress(text, &info->dns_servers[i]);
    }
    __Append(text, "%s\n", info->dns_servers_count == 0 ? "none" : "");
}

int
IfconfigFormatInterface(
    _In_  const struct sys_netif_info* info,
    _Out_ char*                        text,
    _In_  size_t                       capacity)
{
    struct __Text out = { .Buffer = text, .Capacity = capacity };

    __Append(&out, "device %u port %u: %s\n", info->device, info->port, __KindName(info->kind));
    __Append(&out, "  hardware: ");
    __AppendMac(&out, info);
    __Append(&out, "  mtu:      %u\n", info->mtu);
    __Append(&out, "  state:    %s, %s, link %s\n", info->admin_up ? "up" : "down", __AdapterName(info->adapter),
             info->link == SYS_NETIF_LINK_UP ? "up" : "down");

    if (info->mode == SYS_NETIF_MODE_DHCP) {
        __Append(&out, "  config:   DHCP, %s\n", __DhcpName(info->dhcp));
    } else {
        __Append(&out, "  config:   %s\n", info->mode == SYS_NETIF_MODE_NONE ? "none" : "unknown");
    }

    __Append(&out, "  address:  ");
    __AppendAddress(&out, &info->address);
    if (info->address.family != SYS_NETIF_FAMILY_UNSET) {
        __Append(&out, "/%u", info->prefix_length);
    }
    __Append(&out, "\n  router:   ");
    __AppendAddress(&out, &info->router);
    __Append(&out, "\n");
    __AppendDnsServers(&out, info);

    if (info->address.family == SYS_NETIF_FAMILY_UNSET || info->mode != SYS_NETIF_MODE_DHCP) {
        __Append(&out, "  lease:    none\n");
    } else if (info->lease_seconds == __LEASE_WITHOUT_END) {
        __Append(&out, "  lease:    without end\n");
    } else {
        __Append(&out, "  lease:    %u seconds left\n", info->lease_seconds);
    }
    return out.Length < out.Capacity ? 0 : -1;
}
