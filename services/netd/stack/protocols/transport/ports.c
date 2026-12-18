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
 * The port table of a transport protocol. See ports.h for the conflict rules,
 * the ephemeral port search and the order of a lookup.
 *
 * The entries are kept in a slot table (util/slot.h). Every entry is also in
 * one bucket list (util/indexlist.h), picked by its local port, so the
 * functions that look for a port only walk the entries of that bucket.
 */

#include "ports.h"
#include "../../base/util/indexlist.h"
#include "../../base/util/slot.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

// The most buckets a table gets. The hash only uses the port, so more buckets
// than port numbers would stay empty.
#define __MAX_BUCKETS 65536U

struct NetPortTable {
    NetPortConfig_t Config;
    // Which slots hold an entry, and the generation of each slot.
    NetSlotTable_t  Slots;
    // One entry per slot. The array belongs to Slots.
    NetPortEntry_t* Entries;
    // The bucket lists. An entry is in the bucket of its local port. The
    // number of buckets is a power of two, and BucketMask is that number
    // minus one.
    NetIndexList_t* Buckets;
    uint32_t        BucketMask;
    // The place of each entry in its bucket list, indexed by slot.
    NetIndexLink_t* BucketLinks;
    NetPortStats_t  Stats;
};

// Returns the bucket list that the entries with this local port are in.
static NetIndexList_t*
__Bucket(
    _In_ NetPortTable_t* table,
    _In_ uint16_t        port)
{
    return &table->Buckets[port & table->BucketMask];
}

// Returns the number of buckets for a capacity: the smallest power of two that
// is at least the capacity, and no more than __MAX_BUCKETS.
static uint32_t
__BucketCount(
    _In_ uint32_t capacity)
{
    uint32_t count = 1;

    while (count < capacity && count < __MAX_BUCKETS) {
        count <<= 1;
    }
    return count;
}

oserr_t
NetPortTableCreate(
    _In_  const NetPortConfig_t* config,
    _Out_ NetPortTable_t**       tableOut)
{
    NetPortTable_t* table;
    uint32_t        bucketCount;
    uint32_t        i;
    oserr_t         oserr;

    if (config == NULL || tableOut == NULL || config->Random == NULL ||
        config->EphemeralFirst == 0 || config->EphemeralFirst > config->EphemeralLast) {
        return OS_EINVALPARAMS;
    }

    table = calloc(1, sizeof(NetPortTable_t));
    if (table == NULL) {
        ERROR("NET-PORT: failed to allocate a port table");
        return OS_EOOM;
    }

    // The slot table checks the name and the capacity. It logs a failed
    // allocation itself.
    oserr = NetSlotTableInit(&table->Slots, config->Name, config->Capacity, sizeof(NetPortEntry_t));
    if (oserr != OS_EOK) {
        free(table);
        return oserr;
    }

    // From here on NetPortTableDestroy frees what was allocated, since it
    // accepts missing bucket arrays.
    bucketCount = __BucketCount(config->Capacity);
    table->Buckets = calloc(bucketCount, sizeof(NetIndexList_t));
    if (table->Buckets == NULL) {
        ERROR("NET-PORT: failed to allocate %u buckets for the %s port table", bucketCount, config->Name);
        NetPortTableDestroy(table);
        return OS_EOOM;
    }

    table->BucketLinks = calloc(config->Capacity, sizeof(NetIndexLink_t));
    if (table->BucketLinks == NULL) {
        ERROR("NET-PORT: failed to allocate the bucket links of the %s port table", config->Name);
        NetPortTableDestroy(table);
        return OS_EOOM;
    }

    for (i = 0; i < bucketCount; i++) {
        NetIndexListInit(&table->Buckets[i]);
    }
    table->Config = *config;
    table->Entries = table->Slots.Records;
    table->BucketMask = bucketCount - 1;
    *tableOut = table;
    return OS_EOK;
}

void
NetPortTableDestroy(
    _In_ NetPortTable_t* table)
{
    if (table == NULL) {
        return;
    }
    free(table->BucketLinks);
    free(table->Buckets);
    NetSlotTableDestroy(&table->Slots);
    free(table);
}

// Resolves a reference to its entry. Stale references resolve to NULL.
static NetPortEntry_t*
__Resolve(
    _In_ NetPortTable_t*     table,
    _In_ const NetPortRef_t* ref)
{
    return NetSlotTableResolve(&table->Slots, ref->Slot, ref->Generation);
}

// Returns true if address is valid and carries a nonzero zone when required by
// its scope, since received segments always include the arrival interface zone.
static bool
__AddressIsComplete(
    _In_ const NetAddress_t* address)
{
    return NetAddressIsValid(address) && (!NetAddressNeedsZone(address) || address->ZoneId != 0);
}

// Returns true for entry kinds that reserve a local address and port against
// conflicting binds.
static bool
__HoldsLocalPort(
    _In_ enum NetPortKind kind)
{
    return kind == NET_PORT_BOUND || kind == NET_PORT_CONNECTED;
}

// Returns true for entry kinds that include a remote peer address and port.
static bool
__HasRemote(
    _In_ enum NetPortKind kind)
{
    return kind == NET_PORT_CONNECTED || kind == NET_PORT_ACCEPTED;
}

// Checks the rules of a tuple with a remote side: a specified local address,
// and a specified remote address of the same family with a nonzero port. The
// local address must already be complete.
static bool
__ConnectionIsValid(
    _In_ const NetPortTuple_t* tuple)
{
    return !NetAddressIsUnspecified(&tuple->LocalAddress) &&
           __AddressIsComplete(&tuple->RemoteAddress) &&
           tuple->RemoteAddress.Family == tuple->LocalAddress.Family &&
           !NetAddressIsUnspecified(&tuple->RemoteAddress) &&
           tuple->RemotePort != 0;
}

// Checks the kind and the tuple of a new entry against the rules of
// NetPortTableAdd.
static bool
__EntryIsValid(
    _In_ enum NetPortKind      kind,
    _In_ const NetPortTuple_t* tuple)
{
    if (!__AddressIsComplete(&tuple->LocalAddress)) {
        return false;
    }

    switch (kind) {
        case NET_PORT_BOUND:
            return tuple->RemoteAddress.Family == NET_FAMILY_NONE && tuple->RemotePort == 0;
        case NET_PORT_CONNECTED:
            return __ConnectionIsValid(tuple);
        case NET_PORT_ACCEPTED:
            // An accepted connection uses the port of its listener.
            return tuple->LocalPort != 0 && __ConnectionIsValid(tuple);
        default:
            return false;
    }
}

// Tells if two tuples with a remote side and the same local port name the
// same connection. Both sides of both tuples are specified addresses, so they
// are compared as whole values, zones included.
static bool
__IsSameConnection(
    _In_ const NetPortTuple_t* a,
    _In_ const NetPortTuple_t* b)
{
    return NetAddressEquals(&a->LocalAddress, &b->LocalAddress) &&
           NetAddressEquals(&a->RemoteAddress, &b->RemoteAddress) &&
           a->RemotePort == b->RemotePort;
}

// Applies the conflict rules of ports.h to two entries with the same local
// port.
static bool
__EntriesConflict(
    _In_ const NetPortEntry_t* a,
    _In_ const NetPortEntry_t* b)
{
    if (a->Tuple.LocalAddress.Family != b->Tuple.LocalAddress.Family) {
        return false;
    }

    // Two entries with remote peers always conflict if their 4-tuples match,
    // regardless of kind.
    if (__HasRemote(a->Kind) && __HasRemote(b->Kind) &&
        __IsSameConnection(&a->Tuple, &b->Tuple)) {
        return true;
    }

    // An ACCEPTED entry holds no local address. That is how it shares the
    // port of its listener.
    if (!__HoldsLocalPort(a->Kind) || !__HoldsLocalPort(b->Kind)) {
        return false;
    }
    return NetAddressEquals(&a->Tuple.LocalAddress, &b->Tuple.LocalAddress) ||
           NetAddressIsUnspecified(&a->Tuple.LocalAddress) ||
           NetAddressIsUnspecified(&b->Tuple.LocalAddress);
}

// Tells if a candidate entry conflicts with an entry of the table. The entry
// in slot skip is left out, which is how a connect checks an entry against all
// the others. Pass NET_SLOT_NONE to check against every entry.
static bool
__HasConflict(
    _In_ NetPortTable_t*       table,
    _In_ const NetPortEntry_t* candidate,
    _In_ uint32_t              skip)
{
    NetIndexList_t* bucket = __Bucket(table, candidate->Tuple.LocalPort);
    uint32_t        i;

    for (i = bucket->Head; i != NET_SLOT_NONE; i = table->BucketLinks[i].Next) {
        const NetPortEntry_t* other = &table->Entries[i];
        if (i == skip || other->Tuple.LocalPort != candidate->Tuple.LocalPort) {
            continue;
        }
        if (__EntriesConflict(candidate, other)) {
            return true;
        }
    }
    return false;
}

// Sets the local port of a candidate entry to a free port of the ephemeral
// range. The search starts at a random port and wraps around at the end of
// the range, so every port of the range is tried once.
static oserr_t
__PickEphemeralPort(
    _In_    NetPortTable_t* table,
    _InOut_ NetPortEntry_t* candidate)
{
    uint32_t first = table->Config.EphemeralFirst;
    uint32_t rangeSize = (uint32_t)table->Config.EphemeralLast - first + 1;
    uint32_t start = table->Config.Random(table->Config.RandomContext) % rangeSize;
    uint32_t i;

    for (i = 0; i < rangeSize; i++) {
        candidate->Tuple.LocalPort = (uint16_t)(first + (start + i) % rangeSize);
        if (!__HasConflict(table, candidate, NET_SLOT_NONE)) {
            return OS_EOK;
        }
    }
    candidate->Tuple.LocalPort = 0;
    return OS_EADDRINUSE;
}

oserr_t
NetPortTableAdd(
    _In_  NetPortTable_t*       table,
    _In_  enum NetPortKind      kind,
    _In_  const NetPortTuple_t* tuple,
    _In_  uint64_t              socketKey,
    _Out_ NetPortEntry_t*       entryOut)
{
    NetPortEntry_t  candidate;
    NetPortEntry_t* entry;
    oserr_t         oserr;

    if (table == NULL || tuple == NULL || entryOut == NULL || !__EntryIsValid(kind, tuple)) {
        return OS_EINVALPARAMS;
    }

    // A full table refuses before the ephemeral search, which would be wasted.
    if (!NetSlotTableHasFree(&table->Slots)) {
        table->Stats.Full++;
        WARNING("NET-PORT: the %s port table is full (%u entries)", table->Config.Name,
                table->Slots.Capacity);
        return OS_EBUSY;
    }

    // Zero the remote address on BOUND entries regardless of caller padding.
    candidate.Kind = kind;
    candidate.Tuple = *tuple;
    candidate.SocketKey = socketKey;
    if (kind == NET_PORT_BOUND) {
        memset(&candidate.Tuple.RemoteAddress, 0, sizeof(NetAddress_t));
    }

    if (candidate.Tuple.LocalPort == 0) {
        oserr = __PickEphemeralPort(table, &candidate);
        if (oserr != OS_EOK) {
            table->Stats.Exhausted++;
            WARNING("NET-PORT: every %s port from %u to %u is in use", table->Config.Name,
                    table->Config.EphemeralFirst, table->Config.EphemeralLast);
            return oserr;
        }
    } else if (__HasConflict(table, &candidate, NET_SLOT_NONE)) {
        table->Stats.Conflicts++;
        return OS_EADDRINUSE;
    }

    oserr = NetSlotTableTake(&table->Slots, &candidate.Self.Slot, &candidate.Self.Generation);
    if (oserr != OS_EOK) {
        // A free slot was found above, so this is a fault of the slot table.
        ERROR("NET-PORT: taking a free %s port slot failed: %u", table->Config.Name, oserr);
        return oserr;
    }

    entry = &table->Entries[candidate.Self.Slot];
    *entry = candidate;
    NetIndexListAppend(__Bucket(table, entry->Tuple.LocalPort), table->BucketLinks, entry->Self.Slot);
    *entryOut = *entry;
    return OS_EOK;
}

oserr_t
NetPortTableConnect(
    _In_ NetPortTable_t*     table,
    _In_ const NetPortRef_t* ref,
    _In_ const NetAddress_t* localAddress,
    _In_ const NetAddress_t* remoteAddress,
    _In_ uint16_t            remotePort)
{
    NetPortEntry_t* entry;
    NetPortEntry_t  connected;

    if (table == NULL || ref == NULL || localAddress == NULL || remoteAddress == NULL) {
        return OS_EINVALPARAMS;
    }

    entry = __Resolve(table, ref);
    if (entry == NULL) {
        return OS_ENOENT;
    }

    // An accepted connection belongs to its listener, and its peer is fixed.
    if (entry->Kind == NET_PORT_ACCEPTED) {
        return OS_EINVALPARAMS;
    }

    // Replace a wildcard local address with localAddress, or verify a specific
    // local address matches it.
    if (!__AddressIsComplete(localAddress) ||
        localAddress->Family != entry->Tuple.LocalAddress.Family) {
        return OS_EINVALPARAMS;
    }
    if (!NetAddressIsUnspecified(&entry->Tuple.LocalAddress) &&
        !NetAddressEquals(localAddress, &entry->Tuple.LocalAddress)) {
        return OS_EINVALPARAMS;
    }

    connected = *entry;
    connected.Kind = NET_PORT_CONNECTED;
    connected.Tuple.LocalAddress = *localAddress;
    connected.Tuple.RemoteAddress = *remoteAddress;
    connected.Tuple.RemotePort = remotePort;
    if (!__ConnectionIsValid(&connected.Tuple)) {
        return OS_EINVALPARAMS;
    }

    // The entry is checked like a new CONNECTED entry, which also covers the
    // narrowing of a wildcard. The entry itself is left out, so connecting it
    // again to the same peer is not a conflict.
    if (__HasConflict(table, &connected, ref->Slot)) {
        table->Stats.Conflicts++;
        return OS_EADDRINUSE;
    }

    // The local port stays, so the entry stays in its bucket.
    *entry = connected;
    return OS_EOK;
}

oserr_t
NetPortTableRemove(
    _In_ NetPortTable_t*     table,
    _In_ const NetPortRef_t* ref)
{
    NetPortEntry_t* entry;

    if (table == NULL || ref == NULL) {
        return OS_EINVALPARAMS;
    }

    entry = __Resolve(table, ref);
    if (entry == NULL) {
        return OS_ENOENT;
    }

    // Add writes every field of an entry, so the old values can stay in the
    // free slot.
    NetIndexListRemove(__Bucket(table, entry->Tuple.LocalPort), table->BucketLinks, ref->Slot);
    NetSlotTableRelease(&table->Slots, ref->Slot);
    return OS_EOK;
}

oserr_t
NetPortTableGet(
    _In_  NetPortTable_t*     table,
    _In_  const NetPortRef_t* ref,
    _Out_ NetPortEntry_t*     entryOut)
{
    NetPortEntry_t* entry;

    if (table == NULL || ref == NULL || entryOut == NULL) {
        return OS_EINVALPARAMS;
    }

    entry = __Resolve(table, ref);
    if (entry == NULL) {
        return OS_ENOENT;
    }
    *entryOut = *entry;
    return OS_EOK;
}

// Checks the tuple of a received segment against the rules of
// NetPortTableLookup.
static bool
__ReceivedIsValid(
    _In_ const NetPortTuple_t* received)
{
    return __AddressIsComplete(&received->LocalAddress) &&
           !NetAddressIsUnspecified(&received->LocalAddress) &&
           __AddressIsComplete(&received->RemoteAddress) &&
           received->RemoteAddress.Family == received->LocalAddress.Family;
}

oserr_t
NetPortTableLookup(
    _In_  NetPortTable_t*       table,
    _In_  const NetPortTuple_t* received,
    _Out_ NetPortEntry_t*       entryOut)
{
    NetIndexList_t* bucket;
    uint32_t        specific = NET_SLOT_NONE;
    uint32_t        wildcard = NET_SLOT_NONE;
    uint32_t        found;
    uint32_t        i;

    if (table == NULL || received == NULL || entryOut == NULL || !__ReceivedIsValid(received)) {
        return OS_EINVALPARAMS;
    }

    // One walk over the bucket. An entry with a remote side and the same
    // 4-tuple ends the walk at once. The best BOUND entry is remembered until
    // the walk is over, since a 4-tuple match may still follow it.
    bucket = __Bucket(table, received->LocalPort);
    for (i = bucket->Head; i != NET_SLOT_NONE; i = table->BucketLinks[i].Next) {
        const NetPortTuple_t* tuple = &table->Entries[i].Tuple;
        if (tuple->LocalPort != received->LocalPort) {
            continue;
        }
        if (__HasRemote(table->Entries[i].Kind)) {
            if (__IsSameConnection(tuple, received)) {
                *entryOut = table->Entries[i];
                return OS_EOK;
            }
            continue;
        }
        if (NetAddressEquals(&tuple->LocalAddress, &received->LocalAddress)) {
            specific = i;
        } else if (tuple->LocalAddress.Family == received->LocalAddress.Family &&
                   NetAddressIsUnspecified(&tuple->LocalAddress)) {
            wildcard = i;
        }
    }

    found = specific != NET_SLOT_NONE ? specific : wildcard;
    if (found == NET_SLOT_NONE) {
        return OS_ENOENT;
    }
    *entryOut = table->Entries[found];
    return OS_EOK;
}

oserr_t
NetPortTableGetStats(
    _In_  NetPortTable_t* table,
    _Out_ NetPortStats_t* statsOut)
{
    if (table == NULL || statsOut == NULL) {
        return OS_EINVALPARAMS;
    }
    *statsOut = table->Stats;
    statsOut->Entries = table->Slots.UsedCount;
    return OS_EOK;
}
