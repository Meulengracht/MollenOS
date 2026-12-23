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
 * Interface configuration on top of the packet stack.
 *
 * Sets the configuration policy for logical interfaces (currently bringing
 * every Ethernet adapter administratively up and running DHCPv4 on it) and
 * keeps the configuration state and active lease of each interface so callers
 * have one place to read them.
 *
 * Runs on the stack worker through the hooks of stack/control/control.h and
 * sends/receives DHCP datagrams through stack/udp/udp.h. Create it after
 * NetProtocolsAdd and before the worker starts; destroy it only after
 * NetCoreDestroy succeeds so no control hook or UDP callback can run after
 * the free.
 */

#ifndef __NETD_IFCONFIG_IFCONFIG_H__
#define __NETD_IFCONFIG_IFCONFIG_H__

#include "dhcp/client.h"
#include "../stack/api/control/control.h"
#include "../stack/protocols/udp/udp.h"

typedef struct NetIfconfig NetIfconfig_t;

/**
 * @brief How an interface is configured.
 */
enum NetIfconfigMode {
    NET_IFCONFIG_MODE_NONE = 0,
    NET_IFCONFIG_MODE_DHCP
};

/**
 * @brief Configuration state of one interface. Dhcp is filled when Mode is
 * NET_IFCONFIG_MODE_DHCP and zero otherwise.
 */
typedef struct NetIfconfigInterface {
    enum NetIfconfigMode   Mode;
    NetDhcpInterfaceInfo_t Dhcp;
} NetIfconfigInterface_t;

/**
 * @brief Creates the interface configuration layer and registers its hooks
 * with the control module of the stack. Call once before the worker starts.
 *
 * @param control     The control module of the stack (control/control.h).
 * @param udp         The UDP module used for DHCP datagrams.
 * @param ifconfigOut Receives the created object. Free with NetIfconfigDestroy
 *                    after NetCoreDestroy succeeds.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or empty interface
 *         table, OS_EOOM, or the error of NetControlSetHooks.
 */
__EXTERN oserr_t
NetIfconfigCreate(
    _In_  NetControl_t*   control,
    _In_  NetUdp_t*       udp,
    _Out_ NetIfconfig_t** ifconfigOut);

/**
 * @brief Frees an interface configuration object. Must be called only after
 * NetCoreDestroy has succeeded (or on an unstarted stack after NetCoreDestroy).
 */
__EXTERN void
NetIfconfigDestroy(
    _In_ NetIfconfig_t* ifconfig);

/**
 * @brief Copies the configuration mode and active lease state for one
 * interface. Stack worker only.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT if the
 *         interface is not tracked.
 */
__EXTERN oserr_t
NetIfconfigGetInterface(
    _In_  NetIfconfig_t*           ifconfig,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _Out_ NetIfconfigInterface_t*  infoOut);

/**
 * @brief Copies the entry and the configuration of the interface with the
 * lowest zone (NetInterface_t.ZoneId) above afterZone. A zone is never zero and
 * never reused, so a caller that starts with 0 and continues with the last zone
 * sees every interface once. An interface whose setup failed is found too, with
 * the mode NET_IFCONFIG_MODE_NONE. Stack worker only.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT if no
 *         interface has a higher zone.
 */
__EXTERN oserr_t
NetIfconfigNextInterface(
    _In_  NetIfconfig_t*          ifconfig,
    _In_  uint32_t                afterZone,
    _Out_ NetInterface_t*         interfaceOut,
    _Out_ NetIfconfigInterface_t* configOut);

/**
 * @brief Copies out the DHCP client counters. Stack worker only.
 */
__EXTERN void
NetIfconfigGetDhcpStats(
    _In_  NetIfconfig_t*  ifconfig,
    _Out_ NetDhcpStats_t* statsOut);

#endif //!__NETD_IFCONFIG_IFCONFIG_H__
