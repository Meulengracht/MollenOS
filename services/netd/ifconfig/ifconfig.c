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
 * Interface configuration policy and per-interface state on top of
 * stack/control/control.h. See ifconfig.h.
 */

#include "ifconfig-private.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

/**
 * @brief Lifecycle state of the ifconfig instance. Quiescing moves it
 * permanently to NET_IFCONFIG_STATE_QUIESCED.
 */
enum NetIfconfigState {
    NET_IFCONFIG_STATE_RUNNING = 0,
    NET_IFCONFIG_STATE_QUIESCED
};

/**
 * @brief Per-interface policy record stored by interface slot. Interface is set
 * for every Ethernet interface, also when its setup failed and Mode is
 * NET_IFCONFIG_MODE_NONE. It can be stale then, since the slot of such an
 * interface is not cleared when the interface is removed.
 */
typedef struct NetIfconfigSlot {
    enum NetIfconfigMode Mode;
    NetInterfaceRef_t    Interface;
} NetIfconfigSlot_t;

struct NetIfconfig {
    NetControl_t*         Control;
    enum NetIfconfigState State;
    uint32_t              MaxInterfaces;
    NetIfconfigSlot_t*    Slots;
    NetIfconfigDhcp_t     Dhcp;
};

// Finds the tracked slot of an interface, or NULL if unmanaged.
static NetIfconfigSlot_t*
__FindSlot(
    _In_ const NetIfconfig_t*     ifconfig,
    _In_ const NetInterfaceRef_t* interfaceRef)
{
    NetIfconfigSlot_t* slot;

    if (interfaceRef->Slot >= ifconfig->MaxInterfaces) {
        return NULL;
    }
    slot = &ifconfig->Slots[interfaceRef->Slot];
    if (slot->Mode == NET_IFCONFIG_MODE_NONE || !NetInterfaceRefEquals(&slot->Interface, interfaceRef)) {
        return NULL;
    }
    return slot;
}

// Policy for a new interface: bring every Ethernet adapter administratively up
// and run DHCPv4 on it.
static void
__OnAdded(
    _In_ NetIfconfig_t*        ifconfig,
    _In_ const NetInterface_t* entry)
{
    NetIfconfigSlot_t* slot;
    oserr_t            oserr;

    if (entry->Config.Kind != NET_INTERFACE_KIND_ADAPTER || entry->Config.Framing != NET_LINK_FRAMING_ETHERNET) {
        return;
    }
    if (entry->Self.Slot >= ifconfig->MaxInterfaces) {
        ERROR("NET-IFCONFIG: interface slot %u is beyond the %u tracked slots",
              entry->Self.Slot, ifconfig->MaxInterfaces);
        return;
    }
    slot = &ifconfig->Slots[entry->Self.Slot];
    if (slot->Mode != NET_IFCONFIG_MODE_NONE) {
        ERROR("NET-IFCONFIG: interface slot %u still had configuration mode %u", entry->Self.Slot, slot->Mode);
        if (slot->Mode == NET_IFCONFIG_MODE_DHCP) {
            NetIfconfigDhcpOnRemoved(&ifconfig->Dhcp, &slot->Interface);
        }
        memset(slot, 0, sizeof(*slot));
    }

    // The reference is kept before anything can fail, so an interface whose
    // setup failed is still listed (NetIfconfigNextInterface).
    slot->Interface = entry->Self;

    oserr = NetControlSetAdminState(ifconfig->Control, &entry->Self, true);
    if (oserr != OS_EOK) {
        ERROR("NET-IFCONFIG: setting device %u port %u up failed: %u",
              entry->Config.Device, entry->Config.Port, oserr);
        return;
    }

    oserr = NetIfconfigDhcpStartInterface(&ifconfig->Dhcp, entry);
    if (oserr != OS_EOK) {
        ERROR("NET-IFCONFIG: starting DHCP on device %u port %u failed: %u",
              entry->Config.Device, entry->Config.Port, oserr);
        return;
    }

    slot->Mode = NET_IFCONFIG_MODE_DHCP;
}

/**
 * Control module hooks.
 */

static void
__OnInterfaceEvent(
    _In_ void*                      context,
    _In_ uint64_t                   now,
    _In_ const NetInterfaceEvent_t* event)
{
    NetIfconfig_t*     ifconfig = context;
    NetIfconfigSlot_t* slot;

    if (ifconfig->State != NET_IFCONFIG_STATE_RUNNING) {
        return;
    }
    if (event->Kind == NET_INTERFACE_EVENT_ADDED) {
        __OnAdded(ifconfig, &event->Interface);
        return;
    }

    slot = __FindSlot(ifconfig, &event->Interface.Self);
    if (slot == NULL) {
        return;
    }
    if (slot->Mode != NET_IFCONFIG_MODE_DHCP) {
        return;
    }

    switch (event->Kind) {
        case NET_INTERFACE_EVENT_LINK_UP:
            NetIfconfigDhcpOnLinkUp(&ifconfig->Dhcp, &slot->Interface, now);
            break;
        case NET_INTERFACE_EVENT_LINK_DOWN:
        case NET_INTERFACE_EVENT_DETACHED:
            NetIfconfigDhcpOnLinkDown(&ifconfig->Dhcp, &slot->Interface);
            break;
        case NET_INTERFACE_EVENT_REMOVED:
            NetIfconfigDhcpOnRemoved(&ifconfig->Dhcp, &slot->Interface);
            memset(slot, 0, sizeof(*slot));
            break;
        default:
            break;
    }
}

static void
__OnTimer(
    _In_ void*    context,
    _In_ uint64_t now,
    _In_ uint64_t targetId,
    _In_ uint64_t targetGeneration)
{
    NetIfconfig_t* ifconfig = context;

    if (ifconfig->State != NET_IFCONFIG_STATE_RUNNING) {
        return;
    }
    NetIfconfigDhcpOnTimer(&ifconfig->Dhcp, now, targetId, targetGeneration);
}

static void
__Quiesce(
    _In_ void* context)
{
    NetIfconfig_t* ifconfig = context;

    ifconfig->State = NET_IFCONFIG_STATE_QUIESCED;
    NetIfconfigDhcpQuiesce(&ifconfig->Dhcp);
}

/**
 * Public API.
 */

oserr_t
NetIfconfigCreate(
    _In_  NetControl_t*   control,
    _In_  NetUdp_t*       udp,
    _Out_ NetIfconfig_t** ifconfigOut)
{
    NetControlHooks_t hooks;
    NetIfconfig_t*    ifconfig;
    uint32_t          maxInterfaces;
    oserr_t           oserr;

    if (control == NULL || udp == NULL || ifconfigOut == NULL) {
        return OS_EINVALPARAMS;
    }

    maxInterfaces = NetControlGetInterfaceCapacity(control);
    if (maxInterfaces == 0) {
        return OS_EINVALPARAMS;
    }

    ifconfig = calloc(1, sizeof(NetIfconfig_t));
    if (ifconfig == NULL) {
        ERROR("NET-IFCONFIG: failed to allocate interface configuration state");
        return OS_EOOM;
    }
    ifconfig->Slots = calloc(maxInterfaces, sizeof(NetIfconfigSlot_t));
    if (ifconfig->Slots == NULL) {
        ERROR("NET-IFCONFIG: failed to allocate %u interface slots", maxInterfaces);
        free(ifconfig);
        return OS_EOOM;
    }

    oserr = NetIfconfigDhcpInit(&ifconfig->Dhcp, control, udp, maxInterfaces);
    if (oserr != OS_EOK) {
        free(ifconfig->Slots);
        free(ifconfig);
        return oserr;
    }

    ifconfig->Control = control;
    ifconfig->State = NET_IFCONFIG_STATE_RUNNING;
    ifconfig->MaxInterfaces = maxInterfaces;

    memset(&hooks, 0, sizeof(hooks));
    hooks.Context = ifconfig;
    hooks.OnInterfaceEvent = __OnInterfaceEvent;
    hooks.OnTimer = __OnTimer;
    hooks.Quiesce = __Quiesce;
    oserr = NetControlSetHooks(control, &hooks);
    if (oserr != OS_EOK) {
        ERROR("NET-IFCONFIG: registering control hooks failed: %u", oserr);
        NetIfconfigDhcpDestroy(&ifconfig->Dhcp);
        free(ifconfig->Slots);
        free(ifconfig);
        return oserr;
    }

    *ifconfigOut = ifconfig;
    return OS_EOK;
}

void
NetIfconfigDestroy(
    _In_ NetIfconfig_t* ifconfig)
{
    if (ifconfig == NULL) {
        return;
    }
    NetIfconfigDhcpDestroy(&ifconfig->Dhcp);
    free(ifconfig->Slots);
    free(ifconfig);
}

oserr_t
NetIfconfigGetInterface(
    _In_  NetIfconfig_t*           ifconfig,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _Out_ NetIfconfigInterface_t*  infoOut)
{
    const NetIfconfigSlot_t* slot;
    oserr_t                  oserr;

    if (ifconfig == NULL || interfaceRef == NULL || infoOut == NULL) {
        return OS_EINVALPARAMS;
    }
    slot = __FindSlot(ifconfig, interfaceRef);
    if (slot == NULL) {
        return OS_ENOENT;
    }

    memset(infoOut, 0, sizeof(*infoOut));
    infoOut->Mode = slot->Mode;
    if (slot->Mode == NET_IFCONFIG_MODE_DHCP) {
        oserr = NetIfconfigDhcpGetInterface(&ifconfig->Dhcp, interfaceRef, &infoOut->Dhcp);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}

oserr_t
NetIfconfigNextInterface(
    _In_  NetIfconfig_t*          ifconfig,
    _In_  uint32_t                afterZone,
    _Out_ NetInterface_t*         interfaceOut,
    _Out_ NetIfconfigInterface_t* configOut)
{
    const NetIfconfigSlot_t* found = NULL;
    NetInterface_t           entry;
    uint32_t                 i;
    oserr_t                  oserr;

    if (ifconfig == NULL || interfaceOut == NULL || configOut == NULL) {
        return OS_EINVALPARAMS;
    }

    for (i = 0; i < ifconfig->MaxInterfaces; i++) {
        const NetIfconfigSlot_t* slot = &ifconfig->Slots[i];

        if (!NetInterfaceRefIsValid(&slot->Interface)) {
            continue;
        }
        oserr = NetControlGetInterface(ifconfig->Control, &slot->Interface, &entry);
        if (oserr == OS_ENOENT) {
            // The interface was removed (see NetIfconfigSlot_t).
            continue;
        }
        if (oserr != OS_EOK) {
            ERROR("NET-IFCONFIG: reading the interface of slot %u failed: %u", i, oserr);
            return oserr;
        }
        if (entry.ZoneId > afterZone && (found == NULL || entry.ZoneId < interfaceOut->ZoneId)) {
            found = slot;
            *interfaceOut = entry;
        }
    }
    if (found == NULL) {
        return OS_ENOENT;
    }

    memset(configOut, 0, sizeof(*configOut));
    if (found->Mode == NET_IFCONFIG_MODE_NONE) {
        return OS_EOK;
    }
    oserr = NetIfconfigGetInterface(ifconfig, &found->Interface, configOut);
    if (oserr != OS_EOK) {
        ERROR("NET-IFCONFIG: reading the configuration of device %u port %u failed: %u",
              interfaceOut->Config.Device, interfaceOut->Config.Port, oserr);
    }
    return oserr;
}

void
NetIfconfigGetDhcpStats(
    _In_  NetIfconfig_t*  ifconfig,
    _Out_ NetDhcpStats_t* statsOut)
{
    if (ifconfig == NULL || statsOut == NULL) {
        return;
    }
    NetIfconfigDhcpGetStats(&ifconfig->Dhcp, statsOut);
}
