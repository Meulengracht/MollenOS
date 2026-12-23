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
 * Private types and functions shared between ifconfig.c and dhcp.c.
 * Code outside ifconfig/ uses ifconfig.h and never this header.
 */

#ifndef __NETD_IFCONFIG_IFCONFIG_PRIVATE_H__
#define __NETD_IFCONFIG_IFCONFIG_PRIVATE_H__

#include "ifconfig.h"

// The largest UDP payload of a 1500-byte IPv4 packet (1500 - 20 - 8). Replies
// larger than this are dropped and counted in NET_DHCP_DROP_TOO_LONG.
#define NET_IFCONFIG_DHCP_MAX_REPLY 1472

/**
 * @brief Tracks whether a DHCP slot currently has an address and routes
 * installed in the stack tables.
 */
enum NetIfconfigLeaseState {
    NET_IFCONFIG_LEASE_NONE = 0,
    NET_IFCONFIG_LEASE_INSTALLED
};

typedef struct NetIfconfigDhcp NetIfconfigDhcp_t;

/**
 * @brief Per-interface slot pairing a pure DHCP client core with its control
 * timer and installed lease references.
 */
typedef struct NetIfconfigDhcpSlot {
    NetIfconfigDhcp_t*         Dhcp;
    uint32_t                   Slot;
    NetInterfaceRef_t          Interface;
    // The hardware the interface stands for. The log names an interface by it.
    uuid_t                     Device;
    uint32_t                   Port;
    NetTimerRef_t              Timer;
    NetDhcpClient_t            Client;
    enum NetIfconfigLeaseState LeaseState;
    NetDhcpLease_t             InstalledLease;
    NetAddressRef_t            AddressRef;
    // Earliest monotonic time in nanoseconds of the next log line about missing
    // offers. Zero if none was logged since a server last gave or extended a
    // lease.
    uint64_t                   NextNoOfferLog;
} NetIfconfigDhcpSlot_t;

/**
 * @brief Connects one pure NetDhcpClient_t per interface slot to the control
 * module and one shared UDP socket on 0.0.0.0:68.
 */
struct NetIfconfigDhcp {
    NetControl_t*          Control;
    NetUdp_t*              Udp;
    uint32_t               MaxInterfaces;
    // The socket on 0.0.0.0:68. Its generation is zero while it is not open.
    NetUdpSocketRef_t      Socket;
    NetIfconfigDhcpSlot_t* Slots;
    // Shared copy buffer for received UDP payloads on the stack worker.
    uint8_t                ReplyBuffer[NET_IFCONFIG_DHCP_MAX_REPLY];
    NetDhcpStats_t         Stats;
};

/**
 * @brief Initializes the DHCP connecting layer with maxInterfaces slots.
 */
oserr_t
NetIfconfigDhcpInit(
    _Out_ NetIfconfigDhcp_t* dhcp,
    _In_  NetControl_t*      control,
    _In_  NetUdp_t*          udp,
    _In_  uint32_t           maxInterfaces);

/**
 * @brief Frees the per-interface slots of the DHCP connecting layer.
 */
void
NetIfconfigDhcpDestroy(
    _InOut_ NetIfconfigDhcp_t* dhcp);

/**
 * @brief Starts a DHCP client core on an interface that ifconfig brought up.
 */
oserr_t
NetIfconfigDhcpStartInterface(
    _InOut_ NetIfconfigDhcp_t*    dhcp,
    _In_    const NetInterface_t* entry);

/**
 * @brief Reports carrier up to the DHCP client of interfaceRef, if active.
 */
void
NetIfconfigDhcpOnLinkUp(
    _InOut_ NetIfconfigDhcp_t*       dhcp,
    _In_    const NetInterfaceRef_t* interfaceRef,
    _In_    uint64_t                 now);

/**
 * @brief Reports carrier down or detach to the DHCP client of interfaceRef.
 */
void
NetIfconfigDhcpOnLinkDown(
    _InOut_ NetIfconfigDhcp_t*       dhcp,
    _In_    const NetInterfaceRef_t* interfaceRef);

/**
 * @brief Stops the DHCP client of a removed interface and cancels its timer.
 */
void
NetIfconfigDhcpOnRemoved(
    _InOut_ NetIfconfigDhcp_t*       dhcp,
    _In_    const NetInterfaceRef_t* interfaceRef);

/**
 * @brief Delivers an expired control timer to the matching DHCP slot.
 */
void
NetIfconfigDhcpOnTimer(
    _InOut_ NetIfconfigDhcp_t* dhcp,
    _In_    uint64_t           now,
    _In_    uint64_t           targetId,
    _In_    uint64_t           targetGeneration);

/**
 * @brief Cancels all pending timers and closes the shared UDP socket.
 */
void
NetIfconfigDhcpQuiesce(
    _InOut_ NetIfconfigDhcp_t* dhcp);

/**
 * @brief Copies the DHCP client state and lease for one interface.
 */
oserr_t
NetIfconfigDhcpGetInterface(
    _In_  const NetIfconfigDhcp_t* dhcp,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _Out_ NetDhcpInterfaceInfo_t*  infoOut);

/**
 * @brief Copies out the shared DHCP counters.
 */
void
NetIfconfigDhcpGetStats(
    _In_  const NetIfconfigDhcp_t* dhcp,
    _Out_ NetDhcpStats_t*          statsOut);

#endif //!__NETD_IFCONFIG_IFCONFIG_PRIVATE_H__
