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
 * IP output, path selection. These functions keep no state. They read the
 * tables they are given, resolve the zones of a target and choose the
 * interface, the next hop and the source address for it. The path MTU of a
 * choice comes from the path MTU function that the address family set on the
 * engine.
 */

#include "output-private.h"
#include <string.h>

// What the route filter needs to check one interface for a target.
typedef struct __FilterContext {
    NetAddressTable_t*       Addresses;
    const NetOutputTarget_t* Target;
    uint64_t                 Now;
} __FilterContext_t;

// Chooses the source address that an interface gives for a target. A source
// that the target insists on is the only one that can be chosen. An interface
// has no source for a target that requires 0.0.0.0, whatever addresses it has.
// Returns OS_EOK, or OS_ENOENT if the interface has no source for the target.
static oserr_t
__SelectSource(
    _In_  NetAddressTable_t*       addresses,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _In_  const NetOutputTarget_t* target,
    _In_  uint64_t                 now,
    _Out_ NetAddressEntry_t*       sourceOut)
{
    if (target->UnspecifiedSource == NET_OUTPUT_UNSPECIFIED_SOURCE_REQUIRED) {
        return OS_ENOENT;
    }
    return NetAddressTableSelectSource(
        addresses,
        interfaceRef,
        &target->Destination,
        target->HasSource ? &target->Source : NULL,
        now,
        sourceOut
    );
}

// Tells if a target may leave from the unspecified address 0.0.0.0. It does so
// when its interface has no address that fits, or when it requires 0.0.0.0. RFC
// 1122 section 3.2.1.3 allows that source only while a host learns its own
// address. Such a sender pins the interface, asks for no source address and
// sends to the limited broadcast address 255.255.255.255. Every other target
// needs an address of its interface.
static bool
__MayUseUnspecifiedSource(
    _In_ const NetOutputTarget_t* target)
{
    return target->HasInterface && !target->HasSource && NetAddressIsLimitedBroadcast(&target->Destination);
}

// A route is only usable if it leaves through the interface that the target
// insists on, and if that interface can give a source address for the
// destination. A target that may leave from 0.0.0.0 also fits an interface
// that has no source for it.
static bool
__InterfaceFits(
    _In_ void*                 context,
    _In_ const NetInterface_t* interface)
{
    __FilterContext_t* filter = context;
    NetAddressEntry_t  source;
    oserr_t            oserr;

    if (filter->Target->HasInterface &&
        !NetInterfaceRefEquals(&filter->Target->Interface, &interface->Self)) {
        return false;
    }

    oserr = __SelectSource(filter->Addresses, &interface->Self, filter->Target, filter->Now, &source);
    if (oserr == OS_EOK) {
        return true;
    }
    // Checked only after the interface gave no source, so the routes of every
    // other target pay nothing for it.
    return oserr == OS_ENOENT && __MayUseUnspecifiedSource(filter->Target);
}

// Fills in the part of a choice that does not depend on the source: the path,
// its MTU, the delivery and the generation of the address table. Everything
// else is zero.
static void
__StartChoice(
    _In_  NetAddressTable_t*     addresses,
    _In_  const NetPath_t*       path,
    _In_  enum NetOutputDelivery delivery,
    _Out_ NetOutputChoice_t*     choiceOut)
{
    memset(choiceOut, 0, sizeof(*choiceOut));
    choiceOut->Path = *path;
    choiceOut->Delivery = delivery;
    choiceOut->AddressGeneration = NetAddressTableGetGeneration(addresses);
    choiceOut->EffectiveMtu = path->Mtu;
}

// Tells who a destination reaches on a path from a source address. Only a
// destination on the link can be the directed broadcast of the subnet of the
// source. A family test, a 4-byte compare and a masked compare, on values
// that selection has loaded already.
static enum NetOutputDelivery
__DeliveryOf(
    _In_ const NetOutputTarget_t*     target,
    _In_ const NetPath_t*             path,
    _In_ const NetInterfaceAddress_t* source)
{
    if (NetAddressIsLimitedBroadcast(&target->Destination)) {
        return NET_OUTPUT_DELIVERY_LIMITED_BROADCAST;
    }
    if (!path->HasNextHop &&
        NetAddressIsDirectedBroadcast(&target->Destination, &source->Address, source->PrefixLength)) {
        return NET_OUTPUT_DELIVERY_DIRECTED_BROADCAST;
    }
    return NET_OUTPUT_DELIVERY_UNICAST;
}

// Tells if a target may have a choice with this delivery. A broadcast needs a
// target that allows it.
static bool
__MayDeliver(
    _In_ const NetOutputTarget_t* target,
    _In_ enum NetOutputDelivery   delivery)
{
    return delivery == NET_OUTPUT_DELIVERY_UNICAST || target->Broadcast == NET_OUTPUT_BROADCAST_ALLOWED;
}

// Tells if a target names a loopback address. Such an address never leaves the
// host, neither as the destination nor as the source (RFC 1122 section
// 3.2.1.3).
static bool
__IsLoopbackTarget(
    _In_ const NetOutputTarget_t* target)
{
    return NetAddressIsLoopback(&target->Destination) ||
           (target->HasSource && NetAddressIsLoopback(&target->Source));
}

oserr_t
NetOutputSelectChoice(
    _In_  NetRouteTable_t*         routes,
    _In_  NetAddressTable_t*       addresses,
    _In_  const NetOutputTarget_t* target,
    _In_  uint64_t                 now,
    _Out_ NetOutputChoice_t*       choiceOut)
{
    __FilterContext_t      filter = { addresses, target, now };
    NetAddressEntry_t      source;
    NetAddressEntry_t      local;
    NetPath_t              path;
    enum NetOutputDelivery delivery;
    oserr_t                oserr;

    if (routes == NULL || addresses == NULL || target == NULL || choiceOut == NULL ||
        !NetAddressIsValid(&target->Destination) ||
        (target->HasSource && !NetAddressIsValid(&target->Source))) {
        return OS_EINVALPARAMS;
    }

    // Only a pinned limited broadcast may require 0.0.0.0 as its source.
    if (target->UnspecifiedSource == NET_OUTPUT_UNSPECIFIED_SOURCE_REQUIRED &&
        !__MayUseUnspecifiedSource(target)) {
        return OS_EINVALPARAMS;
    }

    // There is no loopback delivery yet, so no path leads to a loopback
    // address. A default route would match it, so it is refused before the
    // routes are read.
    if (__IsLoopbackTarget(target)) {
        return OS_ENETUNREACH;
    }

    // A source that the caller insists on has to exist at all, otherwise the
    // packet can never be sent, however the routes look.
    if (target->HasSource) {
        oserr = NetAddressTableFindLocal(addresses, &target->Source, &local);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    oserr = NetPathSelectFiltered(routes, &target->Destination, __InterfaceFits, &filter, &path);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The filter accepted this interface, so it has a source, or the target
    // may leave from 0.0.0.0. Choosing again gives the one the filter saw.
    oserr = __SelectSource(addresses, &path.Interface, target, now, &source);
    if (oserr != OS_EOK) {
        if (oserr != OS_ENOENT || !__MayUseUnspecifiedSource(target)) {
            return OS_EHOSTUNREACHABLE;
        }
        // Only the limited broadcast may leave from 0.0.0.0.
        if (!__MayDeliver(target, NET_OUTPUT_DELIVERY_LIMITED_BROADCAST)) {
            return OS_EPERMISSIONS;
        }
        // No address entry stands behind 0.0.0.0, so SourceRef stays invalid
        // and no lifetime can change the choice. An address that is added
        // later changes the generation of the address table, and the next
        // packet takes it, unless that packet requires 0.0.0.0.
        __StartChoice(addresses, &path, NET_OUTPUT_DELIVERY_LIMITED_BROADCAST, choiceOut);
        choiceOut->Source.Family = NET_FAMILY_IPV4;
        choiceOut->SourceChange = NET_TIME_NONE;
        return OS_EOK;
    }

    // A broadcast that the target does not allow is refused here, for a send
    // and for a connect alike.
    delivery = __DeliveryOf(target, &path, &source.Value);
    if (!__MayDeliver(target, delivery)) {
        return OS_EPERMISSIONS;
    }
    __StartChoice(addresses, &path, delivery, choiceOut);
    choiceOut->SourceRef = source.Self;
    choiceOut->Source = source.Value.Address;
    choiceOut->SourceChange = NetAddressEntryGetNextChange(&source.Value, now);
    return OS_EOK;
}

// Asks the path MTU function of the address family for the path MTU of a
// choice and lowers the effective MTU to it. Without the function, or without
// a known path MTU, the interface MTU stays the limit.
static oserr_t
__ApplyPathMtu(
    _In_    NetOutput_t*        output,
    _In_    uint64_t            now,
    _In_    const NetAddress_t* destination,
    _InOut_ NetOutputChoice_t*  choice)
{
    const NetOutputFamilyFunctions_t* functions = NetOutputGetFamilyFunctions(output, destination->Family);
    NetPathMtu_t                      pathMtu;
    oserr_t                           oserr;

    if (functions == NULL || functions->PathMtu == NULL) {
        return OS_EOK;
    }

    oserr = functions->PathMtu(functions->PathMtuContext, now, destination, choice, &pathMtu);
    if (oserr == OS_ENOENT) {
        return OS_EOK;
    }
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A path MTU of zero also means that none is known.
    if (pathMtu.Mtu == 0) {
        return OS_EOK;
    }
    choice->PathMtu = pathMtu.Mtu;
    choice->PathMtuGeneration = pathMtu.Generation;
    if (pathMtu.Mtu < choice->EffectiveMtu) {
        choice->EffectiveMtu = pathMtu.Mtu;
    }
    return OS_EOK;
}

// Source and route selection precede the PMTU lookup, because PMTU state may
// differ between paths to the same destination.
oserr_t
NetOutputSelectChoiceWithMtu(
    _In_  NetOutput_t*             output,
    _In_  const NetOutputTarget_t* target,
    _In_  uint64_t                 now,
    _Out_ NetOutputChoice_t*       choiceOut)
{
    NetOutputChoice_t choice;
    oserr_t           oserr;

    oserr = NetOutputSelectChoice(output->Routes, output->Addresses, target, now, &choice);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __ApplyPathMtu(output, now, &target->Destination, &choice);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *choiceOut = choice;
    return OS_EOK;
}

// Resolves the zone of one address against the interface that is pinned so far.
// An address that names a zone pins its interface. An address without a zone
// only takes the zone of the pinned interface when fill is set, so the
// addresses that name a zone are all handled before the ones that need it.
static oserr_t
__ResolveZone(
    _In_    NetInterfaceTable_t* interfaces,
    _InOut_ NetAddress_t*        address,
    _InOut_ bool*                pinned,
    _InOut_ NetInterfaceRef_t*   pinnedInterface,
    _In_    bool                 fill)
{
    NetInterface_t    entry;
    NetInterfaceRef_t zoneInterface;
    oserr_t           oserr;

    if (!NetAddressIsValid(address)) {
        return OS_EINVALPARAMS;
    }
    if (!NetAddressNeedsZone(address)) {
        return OS_EOK;
    }

    if (address->ZoneId != 0) {
        oserr = NetInterfaceTableFindZone(interfaces, address->ZoneId, &zoneInterface);
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (*pinned && !NetInterfaceRefEquals(pinnedInterface, &zoneInterface)) {
            return OS_EINVALPARAMS;
        }
        *pinnedInterface = zoneInterface;
        *pinned = true;
        return OS_EOK;
    }
    if (!fill) {
        return OS_EOK;
    }

    // Without a zone, the interface that is pinned supplies it.
    if (!*pinned) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInterfaceTableGet(interfaces, pinnedInterface, &entry);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return NetAddressNormalizeZone(address, entry.ZoneId);
}

// Makes one pass over the addresses of a target: the destination, and the
// source if the target has one. See __ResolveZone for what fill does.
static oserr_t
__ResolveZones(
    _In_    NetInterfaceTable_t* interfaces,
    _InOut_ NetOutputTarget_t*   target,
    _In_    bool                 fill)
{
    oserr_t oserr;

    oserr = __ResolveZone(interfaces, &target->Destination, &target->HasInterface, &target->Interface, fill);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (!target->HasSource) {
        return OS_EOK;
    }
    return __ResolveZone(interfaces, &target->Source, &target->HasInterface, &target->Interface, fill);
}

oserr_t
NetOutputResolveTarget(
    _In_    NetInterfaceTable_t* interfaces,
    _InOut_ NetOutputTarget_t*   target)
{
    NetOutputTarget_t resolved;
    NetInterface_t    entry;
    oserr_t           oserr;

    if (interfaces == NULL || target == NULL) {
        return OS_EINVALPARAMS;
    }

    // Work on a copy, so the target of the caller is unchanged on failure.
    resolved = *target;

    // An interface that the caller insists on has to exist.
    if (resolved.HasInterface) {
        oserr = NetInterfaceTableGet(interfaces, &resolved.Interface, &entry);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    // The first pass handles the addresses that name a zone, which pins the
    // interface. The second pass gives the zone of that interface to the
    // addresses that name none. The order matters: a source with a zone must
    // be able to pin the interface for a destination without one.
    oserr = __ResolveZones(interfaces, &resolved, false);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __ResolveZones(interfaces, &resolved, true);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *target = resolved;
    return OS_EOK;
}
