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
 * Static route table. Routes are kept in a slot table (util/slot.h) and found
 * by a linear scan, which is enough for the small tables of the first stack
 * stage.
 */

#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

#include "route.h"
#include "../../base/util/slot.h"

// A route is found by its value. No reference to a route slot is handed out,
// so the generations of the slots are never compared.
typedef struct __RouteRecord {
    NetRoute_t Route;
    // Insertion order. It is the last tie-break in route selection, so two
    // equal routes always resolve the same way.
    uint64_t   Sequence;
} __RouteRecord_t;

struct NetRouteTable {
    NetInterfaceTable_t* Interfaces;
    // Which slots hold a route.
    NetSlotTable_t       Slots;
    // One record per slot. The array belongs to Slots. The record of a slot
    // that is not in use is zeroed.
    __RouteRecord_t*     Records;
    // Changes with every add and remove, so a path or a lookup result that was
    // copied out earlier can tell that the routes have changed since.
    uint64_t             Generation;
    // The Sequence that the next route gets.
    uint64_t             NextSequence;
};

// Checks the first prefixLength bits of two addresses of the same family.
static bool
__PrefixMatches(
    _In_ const NetAddress_t* prefix,
    _In_ uint32_t            prefixLength,
    _In_ const NetAddress_t* address)
{
    uint32_t wholeBytes = prefixLength / 8;
    uint32_t remainder  = prefixLength % 8;
    uint8_t  mask;

    if (prefix->Family != address->Family) {
        return false;
    }
    if (memcmp(prefix->Bytes, address->Bytes, wholeBytes) != 0) {
        return false;
    }
    if (remainder == 0) {
        return true;
    }
    mask = (uint8_t)(0xFF << (8 - remainder));
    return ((prefix->Bytes[wholeBytes] ^ address->Bytes[wholeBytes]) & mask) == 0;
}

// A route destination must not have bits set beyond its prefix length.
static bool
__HasHostBits(
    _In_ const NetAddress_t* destination,
    _In_ uint32_t            prefixLength)
{
    uint32_t i;

    for (i = prefixLength; i < NetAddressGetBits(destination->Family); i++) {
        // Test bit i of the destination, counting from the most significant bit.
        if (destination->Bytes[i / 8] & (0x80 >> (i % 8))) {
            return true;
        }
    }
    return false;
}

static bool
__SameRoute(
    _In_ const NetRoute_t* a,
    _In_ const NetRoute_t* b)
{
    return a->PrefixLength == b->PrefixLength &&
           a->Metric == b->Metric &&
           NetInterfaceRefEquals(&a->Interface, &b->Interface) &&
           NetAddressEquals(&a->Destination, &b->Destination);
}

// Both add and remove resolve omitted zones from the route's interface. The
// stored route and the key used to remove it therefore use the same address.
static oserr_t
__NormalizeRoute(
    _In_  NetRouteTable_t*  table,
    _In_  const NetRoute_t* route,
    _Out_ NetRoute_t*       normalizedOut)
{
    NetInterface_t current;
    NetRoute_t     normalized;
    oserr_t        oserr;

    if (table == NULL || route == NULL ||
        !NetAddressIsValid(&route->Destination) ||
        route->PrefixLength > NetAddressGetBits(route->Destination.Family) ||
        __HasHostBits(&route->Destination, route->PrefixLength)) {
        return OS_EINVALPARAMS;
    }
    if (route->HasNextHop &&
        (!NetAddressIsValid(&route->NextHop) ||
         route->NextHop.Family != route->Destination.Family)) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInterfaceTableGet(table->Interfaces, &route->Interface, &current);
    if (oserr != OS_EOK) {
        return oserr;
    }

    normalized = *route;
    oserr = NetAddressNormalizeZone(&normalized.Destination, current.ZoneId);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (normalized.HasNextHop) {
        oserr = NetAddressNormalizeZone(&normalized.NextHop, current.ZoneId);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    *normalizedOut = normalized;
    return OS_EOK;
}

oserr_t
NetRouteTableCreate(
    _In_  NetInterfaceTable_t* interfaces,
    _In_  uint32_t             capacity,
    _Out_ NetRouteTable_t**    tableOut)
{
    NetRouteTable_t* table;
    oserr_t          oserr;

    if (interfaces == NULL || capacity == 0 || tableOut == NULL) {
        return OS_EINVALPARAMS;
    }

    table = calloc(1, sizeof(NetRouteTable_t));
    if (table == NULL) {
        ERROR("NET-ROUTE: failed to allocate the route table");
        return OS_EOOM;
    }

    // The slot table logs why it could not be set up.
    oserr = NetSlotTableInit(&table->Slots, "route", capacity, sizeof(__RouteRecord_t));
    if (oserr != OS_EOK) {
        free(table);
        return oserr;
    }
    table->Records = table->Slots.Records;
    table->Interfaces = interfaces;

    // A zeroed path or lookup result carries generation zero, so the table
    // starts at one and such a value never counts as current.
    table->Generation = 1;
    *tableOut = table;
    return OS_EOK;
}

void
NetRouteTableDestroy(
    _In_ NetRouteTable_t* table)
{
    if (table == NULL) {
        return;
    }
    NetSlotTableDestroy(&table->Slots);
    free(table);
}

uint64_t
NetRouteTableGetGeneration(
    _In_ NetRouteTable_t* table)
{
    return table->Generation;
}

// Removes the route of a slot and gives the slot back to the table. The caller
// changes the table generation.
static void
__Free(
    _In_ NetRouteTable_t* table,
    _In_ uint32_t         slot)
{
    memset(&table->Records[slot], 0, sizeof(__RouteRecord_t));
    NetSlotTableRelease(&table->Slots, slot);
}

oserr_t
NetRouteTableAdd(
    _In_ NetRouteTable_t*  table,
    _In_ const NetRoute_t* route)
{
    NetRoute_t       normalized;
    __RouteRecord_t* record;
    uint32_t         slot;
    uint64_t         slotGeneration;
    oserr_t          oserr;
    uint32_t         i;

    oserr = __NormalizeRoute(table, route, &normalized);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The route must be new, and the slot is only taken once that is known.
    for (i = 0; i < table->Slots.Capacity; i++) {
        if (NetSlotTableIsUsed(&table->Slots, i) &&
            __SameRoute(&table->Records[i].Route, &normalized)) {
            return OS_EEXISTS;
        }
    }

    oserr = NetSlotTableTake(&table->Slots, &slot, &slotGeneration);
    if (oserr != OS_EOK) {
        // OS_EBUSY: the table is full.
        return oserr;
    }

    record = &table->Records[slot];
    record->Route = normalized;
    record->Sequence = table->NextSequence++;
    table->Generation++;
    return OS_EOK;
}

oserr_t
NetRouteTableRemove(
    _In_ NetRouteTable_t*  table,
    _In_ const NetRoute_t* route)
{
    NetRoute_t normalized;
    oserr_t    oserr;
    uint32_t   i;

    oserr = __NormalizeRoute(table, route, &normalized);
    if (oserr != OS_EOK) {
        return oserr;
    }

    for (i = 0; i < table->Slots.Capacity; i++) {
        if (NetSlotTableIsUsed(&table->Slots, i) &&
            __SameRoute(&table->Records[i].Route, &normalized)) {
            __Free(table, i);
            table->Generation++;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

uint32_t
NetRouteTableRemoveInterface(
    _In_ NetRouteTable_t*         table,
    _In_ const NetInterfaceRef_t* ref)
{
    uint32_t removed = 0;
    uint32_t i;

    for (i = 0; i < table->Slots.Capacity; i++) {
        if (NetSlotTableIsUsed(&table->Slots, i) &&
            NetInterfaceRefEquals(&table->Records[i].Route.Interface, ref)) {
            __Free(table, i);
            removed++;
        }
    }

    // Paths only need to look again when a route actually went away.
    if (removed != 0) {
        table->Generation++;
    }
    return removed;
}

// Returns true if candidate is a better match than the current best.
static bool
__IsBetter(
    _In_ const __RouteRecord_t* candidate,
    _In_ const __RouteRecord_t* best)
{
    if (candidate->Route.PrefixLength != best->Route.PrefixLength) {
        return candidate->Route.PrefixLength > best->Route.PrefixLength;
    }
    if (candidate->Route.Metric != best->Route.Metric) {
        return candidate->Route.Metric < best->Route.Metric;
    }
    return candidate->Sequence < best->Sequence;
}

// Tells if a route slot holds a route that leads to a destination: the zone
// and the prefix match, and the interface of the route still exists. Fills in
// the current entry of that interface.
static bool
__LeadsTo(
    _In_  NetRouteTable_t*    table,
    _In_  uint32_t            slot,
    _In_  const NetAddress_t* destination,
    _Out_ NetInterface_t*     interfaceOut)
{
    const __RouteRecord_t* record = &table->Records[slot];
    oserr_t                oserr;

    if (!NetSlotTableIsUsed(&table->Slots, slot) ||
        record->Route.Destination.ZoneId != destination->ZoneId ||
        !__PrefixMatches(&record->Route.Destination, record->Route.PrefixLength, destination)) {
        return false;
    }

    // An interface can be removed without its routes being cleaned up yet.
    // OS_ENOENT is the normal answer for such a route, and it is skipped.
    oserr = NetInterfaceTableGet(table->Interfaces, &record->Route.Interface, interfaceOut);
    return oserr == OS_EOK;
}

// Finds the best route to a destination among all that lead there, whatever
// the state of their interfaces. Returns NULL if no route leads there.
static const __RouteRecord_t*
__SelectRoute(
    _In_ NetRouteTable_t*    table,
    _In_ const NetAddress_t* destination)
{
    const __RouteRecord_t* best = NULL;
    NetInterface_t         current;
    uint32_t               i;

    for (i = 0; i < table->Slots.Capacity; i++) {
        const __RouteRecord_t* record = &table->Records[i];
        if (!__LeadsTo(table, i, destination, &current)) {
            continue;
        }
        if (best == NULL || __IsBetter(record, best)) {
            best = record;
        }
    }
    return best;
}

// Finds the best route to a destination that frames can leave through now:
// its interface is usable, and the filter accepts that interface. A NULL
// filter accepts every interface. matchedOut tells if any route led to the
// destination at all, so the caller can tell "no route" from "no usable one".
static const __RouteRecord_t*
__SelectUsableRoute(
    _In_  NetRouteTable_t*    table,
    _In_  const NetAddress_t* destination,
    _In_  NetPathFilter_t     filter,
    _In_  void*               filterContext,
    _Out_ bool*               matchedOut)
{
    const __RouteRecord_t* best = NULL;
    NetInterface_t         current;
    uint32_t               i;

    *matchedOut = false;
    for (i = 0; i < table->Slots.Capacity; i++) {
        const __RouteRecord_t* record = &table->Records[i];
        if (!__LeadsTo(table, i, destination, &current)) {
            continue;
        }
        *matchedOut = true;
        if (!NetInterfaceIsUsable(&current)) {
            continue;
        }
        if (filter != NULL && !filter(filterContext, &current)) {
            continue;
        }
        if (best == NULL || __IsBetter(record, best)) {
            best = record;
        }
    }
    return best;
}

oserr_t
NetRouteTableLookup(
    _In_  NetRouteTable_t*    table,
    _In_  const NetAddress_t* destination,
    _Out_ NetRouteResult_t*   resultOut)
{
    const __RouteRecord_t* best;

    if (table == NULL || destination == NULL || resultOut == NULL ||
        !NetAddressIsValid(destination)) {
        return OS_EINVALPARAMS;
    }

    best = __SelectRoute(table, destination);
    if (best == NULL) {
        return OS_ENOENT;
    }

    memset(resultOut, 0, sizeof(NetRouteResult_t));
    resultOut->Interface = best->Route.Interface;
    resultOut->HasNextHop = best->Route.HasNextHop;
    resultOut->NextHop = best->Route.NextHop;
    resultOut->Metric = best->Route.Metric;
    resultOut->ConfigGeneration = table->Generation;
    return OS_EOK;
}

oserr_t
NetPathSelect(
    _In_  NetRouteTable_t*    table,
    _In_  const NetAddress_t* destination,
    _Out_ NetPath_t*          pathOut)
{
    return NetPathSelectFiltered(table, destination, NULL, NULL, pathOut);
}

oserr_t
NetPathSelectFiltered(
    _In_  NetRouteTable_t*    table,
    _In_  const NetAddress_t* destination,
    _In_  NetPathFilter_t     filter,
    _In_  void*               filterContext,
    _Out_ NetPath_t*          pathOut)
{
    const __RouteRecord_t* best;
    NetInterface_t         current;
    bool                   matched;
    oserr_t                oserr;

    if (table == NULL || destination == NULL || pathOut == NULL ||
        !NetAddressIsValid(destination)) {
        return OS_EINVALPARAMS;
    }

    best = __SelectUsableRoute(table, destination, filter, filterContext, &matched);
    if (best == NULL) {
        return matched ? OS_EHOSTUNREACHABLE : OS_ENETUNREACH;
    }
    oserr = NetInterfaceTableGet(table->Interfaces, &best->Route.Interface, &current);
    if (oserr != OS_EOK) {
        return oserr;
    }

    memset(pathOut, 0, sizeof(NetPath_t));
    pathOut->Interface = best->Route.Interface;
    if (current.Binding.InstanceId != 0) {
        pathOut->Binding.Interface = current.Self;
        pathOut->Binding.Generation = current.Binding.Generation;
    }
    pathOut->HasNextHop = best->Route.HasNextHop;
    pathOut->NextHop = best->Route.NextHop;
    pathOut->Metric = best->Route.Metric;
    pathOut->Mtu = current.Config.Mtu;
    pathOut->ConfigGeneration = table->Generation;
    pathOut->InterfaceGeneration = NetInterfaceTableGetGeneration(table->Interfaces);
    return OS_EOK;
}

bool
NetPathIsCurrent(
    _In_ NetRouteTable_t* table,
    _In_ const NetPath_t* path)
{
    return path->ConfigGeneration == table->Generation &&
           path->InterfaceGeneration == NetInterfaceTableGetGeneration(table->Interfaces);
}
