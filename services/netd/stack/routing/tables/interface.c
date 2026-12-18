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
 * Interface table. See interface.h for the rules each operation follows.
 */

#include "interface.h"
#include "../../base/util/slot.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

struct NetInterfaceTable {
    // Which slots hold an interface, and the generation of each slot.
    NetSlotTable_t  Slots;
    // One entry per slot. The array belongs to Slots. The entry of a slot
    // that is not in use is zeroed.
    NetInterface_t* Entries;
    // Changes with every add, remove and state change, so work that depends on
    // the state of an interface can tell that it must check again.
    uint64_t        Generation;
    // The zone that the next interface gets. Zones are never reused.
    uint32_t        NextZone;
};

oserr_t
NetInterfaceTableCreate(
    _In_  uint32_t              capacity,
    _Out_ NetInterfaceTable_t** tableOut)
{
    NetInterfaceTable_t* table;
    oserr_t              oserr;

    if (capacity == 0 || tableOut == NULL) {
        return OS_EINVALPARAMS;
    }

    table = calloc(1, sizeof(NetInterfaceTable_t));
    if (table == NULL) {
        ERROR("NET-IF: failed to allocate the interface table");
        return OS_EOOM;
    }

    // The slot table logs why it could not be set up.
    oserr = NetSlotTableInit(&table->Slots, "interface", capacity, sizeof(NetInterface_t));
    if (oserr != OS_EOK) {
        free(table);
        return oserr;
    }
    table->Entries = table->Slots.Records;
    table->NextZone = 1;
    *tableOut = table;
    return OS_EOK;
}

void
NetInterfaceTableDestroy(
    _In_ NetInterfaceTable_t* table)
{
    if (table == NULL) {
        return;
    }
    NetSlotTableDestroy(&table->Slots);
    free(table);
}

// Resolves a reference to its entry. Stale references resolve to NULL.
static NetInterface_t*
__Resolve(
    _In_ NetInterfaceTable_t*     table,
    _In_ const NetInterfaceRef_t* ref)
{
    if (table == NULL || ref == NULL) {
        return NULL;
    }
    return NetSlotTableResolve(&table->Slots, ref->Slot, ref->Generation);
}

// Checks the rules a new interface must follow. An adapter interface needs a
// known framing. A loopback interface has no device, no port and no framing.
static bool
__ConfigIsValid(
    _In_ const NetInterfaceConfig_t* config)
{
    if (config->Mtu == 0) {
        return false;
    }
    switch (config->Kind) {
        case NET_INTERFACE_KIND_ADAPTER:
            return config->Framing != NET_LINK_FRAMING_UNKNOWN;
        case NET_INTERFACE_KIND_LOOPBACK:
            return config->Device == 0 && config->Port == 0 &&
                   config->Framing == NET_LINK_FRAMING_UNKNOWN;
        default:
            return false;
    }
}

// Tells if a slot holds the adapter interface of a device port.
static bool
__IsAdapterPort(
    _In_ const NetInterfaceTable_t* table,
    _In_ uint32_t                   slot,
    _In_ uuid_t                     device,
    _In_ uint32_t                   port)
{
    const NetInterface_t* entry = &table->Entries[slot];

    return NetSlotTableIsUsed(&table->Slots, slot) &&
           entry->Config.Kind == NET_INTERFACE_KIND_ADAPTER &&
           entry->Config.Device == device &&
           entry->Config.Port == port;
}

oserr_t
NetInterfaceTableAdd(
    _In_  NetInterfaceTable_t*        table,
    _In_  const NetInterfaceConfig_t* config,
    _Out_ NetInterfaceRef_t*          refOut)
{
    NetInterface_t*   entry;
    NetInterfaceRef_t self;
    uint32_t          i;
    oserr_t           oserr;

    if (table == NULL || config == NULL || refOut == NULL || !__ConfigIsValid(config)) {
        return OS_EINVALPARAMS;
    }

    // Every reason to refuse is checked first, so that nothing is modified
    // before we know the interface can be added.
    if (config->Kind == NET_INTERFACE_KIND_ADAPTER) {
        for (i = 0; i < table->Slots.Capacity; i++) {
            if (__IsAdapterPort(table, i, config->Device, config->Port)) {
                WARNING("NET-IF: interface for device %u port %u is already registered",
                        config->Device, config->Port);
                return OS_EEXISTS;
            }
        }
    }
    if (!NetSlotTableHasFree(&table->Slots)) {
        return OS_EBUSY;
    }
    if (table->NextZone == 0) {
        return OS_EOVERFLOW;
    }

    oserr = NetSlotTableTake(&table->Slots, &self.Slot, &self.Generation);
    if (oserr != OS_EOK) {
        ERROR("NET-IF: taking a free interface slot failed: %u", oserr);
        return oserr;
    }

    table->Generation++;
    entry = &table->Entries[self.Slot];
    memset(entry, 0, sizeof(NetInterface_t));
    entry->ZoneId = table->NextZone++;
    entry->Self = self;
    entry->Config = *config;
    // A binding reference with generation zero names no binding, so the
    // binding generation starts at one.
    entry->Binding.Generation = 1;
    entry->Binding.AdapterState = NET_INTERFACE_ADAPTER_UNAVAILABLE;
    *refOut = self;
    return OS_EOK;
}

oserr_t
NetInterfaceTableRemove(
    _In_ NetInterfaceTable_t*     table,
    _In_ const NetInterfaceRef_t* ref)
{
    NetInterface_t* entry = __Resolve(table, ref);
    if (entry == NULL) {
        return OS_ENOENT;
    }
    if (entry->Binding.InstanceId != 0) {
        return OS_EBUSY;
    }

    table->Generation++;
    memset(entry, 0, sizeof(NetInterface_t));
    NetSlotTableRelease(&table->Slots, ref->Slot);
    return OS_EOK;
}

oserr_t
NetInterfaceTableGet(
    _In_  NetInterfaceTable_t*     table,
    _In_  const NetInterfaceRef_t* ref,
    _Out_ NetInterface_t*          interfaceOut)
{
    NetInterface_t* entry = __Resolve(table, ref);
    if (entry == NULL) {
        return OS_ENOENT;
    }
    if (interfaceOut == NULL) {
        return OS_EINVALPARAMS;
    }
    *interfaceOut = *entry;
    return OS_EOK;
}

oserr_t
NetInterfaceTableFind(
    _In_  NetInterfaceTable_t* table,
    _In_  uuid_t               device,
    _In_  uint32_t             port,
    _Out_ NetInterfaceRef_t*   refOut)
{
    uint32_t i;

    if (table == NULL || refOut == NULL) {
        return OS_EINVALPARAMS;
    }
    for (i = 0; i < table->Slots.Capacity; i++) {
        if (__IsAdapterPort(table, i, device, port)) {
            *refOut = table->Entries[i].Self;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

oserr_t
NetInterfaceTableFindZone(
    _In_  NetInterfaceTable_t* table,
    _In_  uint32_t             zoneId,
    _Out_ NetInterfaceRef_t*   refOut)
{
    uint32_t i;

    if (table == NULL || refOut == NULL || zoneId == 0) {
        return OS_EINVALPARAMS;
    }
    for (i = 0; i < table->Slots.Capacity; i++) {
        if (NetSlotTableIsUsed(&table->Slots, i) && table->Entries[i].ZoneId == zoneId) {
            *refOut = table->Entries[i].Self;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

static void
__MakeBindingRef(
    _In_  const NetInterface_t* entry,
    _Out_ NetBindingRef_t*      bindingOut)
{
    bindingOut->Interface = entry->Self;
    bindingOut->Generation = entry->Binding.Generation;
}

oserr_t
NetInterfaceTableFindBinding(
    _In_  NetInterfaceTable_t* table,
    _In_  uuid_t               device,
    _In_  uint32_t             port,
    _In_  uint64_t             instanceId,
    _Out_ NetBindingRef_t*     bindingOut)
{
    uint32_t i;

    if (table == NULL || bindingOut == NULL || instanceId == 0) {
        return OS_EINVALPARAMS;
    }
    for (i = 0; i < table->Slots.Capacity; i++) {
        if (__IsAdapterPort(table, i, device, port) &&
            table->Entries[i].Binding.InstanceId == instanceId) {
            __MakeBindingRef(&table->Entries[i], bindingOut);
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

oserr_t
NetInterfaceTableGetBinding(
    _In_  NetInterfaceTable_t*     table,
    _In_  const NetInterfaceRef_t* ref,
    _Out_ NetBindingRef_t*         bindingOut)
{
    NetInterface_t* entry = __Resolve(table, ref);
    if (entry == NULL) {
        return OS_ENOENT;
    }
    if (bindingOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (entry->Binding.InstanceId == 0) {
        return OS_ENOTCONNECTED;
    }
    __MakeBindingRef(entry, bindingOut);
    return OS_EOK;
}

oserr_t
NetInterfaceTableGetArrival(
    _In_  NetInterfaceTable_t*  table,
    _In_  NetPacketContext_t*   packets,
    _In_  const NetPacketRef_t* packet,
    _Out_ NetInterface_t*       interfaceOut)
{
    NetPacketMetadata_t metadata;
    NetInterface_t      interface;
    oserr_t             oserr;

    if (interfaceOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // The caller holds the packet, so a failure to read it is a fault of the
    // stack. That is why it is logged as an error.
    oserr = NetPacketGetMetadata(packets, packet, &metadata);
    if (oserr != OS_EOK) {
        ERROR("NET-IF: reading which binding a received packet came through failed: %u", oserr);
        return oserr;
    }

    // OS_ENOENT is the normal answer for an interface that was removed while
    // the packet waited.
    oserr = NetInterfaceTableGet(table, &metadata.Binding.Interface, &interface);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (!NetInterfaceHasBinding(&interface, &metadata.Binding) || !NetInterfaceIsUsable(&interface)) {
        return OS_ENOTCONNECTED;
    }
    *interfaceOut = interface;
    return OS_EOK;
}

// Resolves a binding reference to its entry. A binding that was detached, or
// replaced by a later attach, resolves to NULL.
static NetInterface_t*
__ResolveBinding(
    _In_ NetInterfaceTable_t*   table,
    _In_ const NetBindingRef_t* binding)
{
    NetInterface_t* entry;

    if (binding == NULL) {
        return NULL;
    }
    entry = __Resolve(table, &binding->Interface);
    if (entry == NULL || !NetInterfaceHasBinding(entry, binding)) {
        return NULL;
    }
    return entry;
}

oserr_t
NetInterfaceTableAttach(
    _In_  NetInterfaceTable_t*        table,
    _In_  const NetInterfaceRef_t*    ref,
    _In_  const NetInterfaceAttach_t* attach,
    _Out_ NetBindingRef_t*            bindingOut)
{
    NetInterface_t* entry = __Resolve(table, ref);
    uint32_t        i;

    if (entry == NULL) {
        return OS_ENOENT;
    }
    if (attach == NULL || bindingOut == NULL || attach->InstanceId == 0 || attach->Mtu == 0 ||
        entry->Config.Kind != NET_INTERFACE_KIND_ADAPTER) {
        return OS_EINVALPARAMS;
    }
    if (entry->Binding.InstanceId != 0) {
        return OS_EBUSY;
    }
    for (i = 0; i < table->Slots.Capacity; i++) {
        if (NetSlotTableIsUsed(&table->Slots, i) &&
            table->Entries[i].Binding.InstanceId == attach->InstanceId) {
            WARNING("NET-IF: instance %llu is already attached to an interface",
                    (unsigned long long)attach->InstanceId);
            return OS_EEXISTS;
        }
    }

    table->Generation++;
    entry->Config.Mtu = attach->Mtu;
    memcpy(entry->Config.Mac, attach->Mac, NET_MAC_SIZE);
    entry->Binding.InstanceId = attach->InstanceId;
    entry->Binding.Generation++;
    entry->Binding.CarrierUp = false;
    entry->Binding.AdapterState = NET_INTERFACE_ADAPTER_UNAVAILABLE;
    __MakeBindingRef(entry, bindingOut);
    return OS_EOK;
}

oserr_t
NetInterfaceTableDetach(
    _In_ NetInterfaceTable_t*     table,
    _In_ const NetInterfaceRef_t* ref)
{
    NetInterface_t* entry = __Resolve(table, ref);
    if (entry == NULL) {
        return OS_ENOENT;
    }
    if (entry->Binding.InstanceId == 0) {
        return OS_ENOTCONNECTED;
    }

    table->Generation++;
    entry->Binding.InstanceId = 0;
    entry->Binding.Generation++;
    entry->Binding.CarrierUp = false;
    entry->Binding.AdapterState = NET_INTERFACE_ADAPTER_UNAVAILABLE;
    return OS_EOK;
}

oserr_t
NetInterfaceTableSetAdminState(
    _In_ NetInterfaceTable_t*     table,
    _In_ const NetInterfaceRef_t* ref,
    _In_ bool                     adminUp)
{
    NetInterface_t* entry = __Resolve(table, ref);
    if (entry == NULL) {
        return OS_ENOENT;
    }
    table->Generation++;
    entry->AdminUp = adminUp;
    return OS_EOK;
}

oserr_t
NetInterfaceTableSetAdapterState(
    _In_ NetInterfaceTable_t*          table,
    _In_ const NetBindingRef_t*        binding,
    _In_ enum NetInterfaceAdapterState state)
{
    NetInterface_t* entry = __ResolveBinding(table, binding);
    if (entry == NULL) {
        return OS_ENOENT;
    }
    table->Generation++;
    entry->Binding.AdapterState = state;
    return OS_EOK;
}

oserr_t
NetInterfaceTableSetCarrier(
    _In_ NetInterfaceTable_t*   table,
    _In_ const NetBindingRef_t* binding,
    _In_ bool                   carrierUp)
{
    NetInterface_t* entry = __ResolveBinding(table, binding);
    if (entry == NULL) {
        return OS_ENOENT;
    }
    table->Generation++;
    entry->Binding.CarrierUp = carrierUp;
    return OS_EOK;
}

oserr_t
NetInterfaceTableSetMtu(
    _In_ NetInterfaceTable_t*     table,
    _In_ const NetInterfaceRef_t* ref,
    _In_ uint32_t                 mtu)
{
    NetInterface_t* entry = __Resolve(table, ref);
    if (entry == NULL) {
        return OS_ENOENT;
    }
    if (mtu == 0) {
        return OS_EINVALPARAMS;
    }
    table->Generation++;
    entry->Config.Mtu = mtu;
    return OS_EOK;
}

uint64_t
NetInterfaceTableGetGeneration(
    _In_ NetInterfaceTable_t* table)
{
    return table->Generation;
}

uint32_t
NetInterfaceTableGetCapacity(
    _In_ const NetInterfaceTable_t* table)
{
    if (table == NULL) {
        return 0;
    }
    return table->Slots.Capacity;
}
