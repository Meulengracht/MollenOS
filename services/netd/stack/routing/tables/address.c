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
 * Address table and source address selection. See address.h for the rules each
 * operation follows.
 */

#include "address.h"
#include "../../base/util/slot.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

typedef struct __AddressRecord {
    NetAddressEntry_t Entry;
    // Insertion order. It is the last tie-break in source selection.
    uint64_t          Sequence;
} __AddressRecord_t;

struct NetAddressTable {
    NetInterfaceTable_t* Interfaces;
    // Which slots hold an address, and the generation of each slot.
    NetSlotTable_t       Slots;
    // One record per slot. The array belongs to Slots. The record of a slot
    // that is not in use is zeroed.
    __AddressRecord_t*   Records;
    // Changes with every add, remove, state change and lifetime change, so
    // work that depends on an address can tell that it must check again.
    uint64_t             Generation;
    // The Sequence that the next address gets.
    uint64_t             NextSequence;
};

enum NetAddressState
NetAddressEntryGetEffectiveState(
    _In_ const NetInterfaceAddress_t* value,
    _In_ uint64_t                     now)
{
    if (value->State == NET_ADDRESS_TENTATIVE || value->State == NET_ADDRESS_INVALID) {
        return value->State;
    }
    if (value->ValidUntil != NET_TIME_NONE && now >= value->ValidUntil) {
        return NET_ADDRESS_INVALID;
    }
    if (value->State == NET_ADDRESS_PREFERRED &&
        value->PreferredUntil != NET_TIME_NONE && now >= value->PreferredUntil) {
        return NET_ADDRESS_DEPRECATED;
    }
    return value->State;
}

// Tells if an address may be used at time now, as a source or as the address
// a packet is accepted for. That is the case while it is preferred or
// deprecated. A tentative address is still being checked, and an invalid one
// is no longer assigned.
static bool
__IsUsableAt(
    _In_ const NetInterfaceAddress_t* value,
    _In_ uint64_t                     now)
{
    enum NetAddressState state = NetAddressEntryGetEffectiveState(value, now);

    return state == NET_ADDRESS_PREFERRED || state == NET_ADDRESS_DEPRECATED;
}

uint64_t
NetAddressEntryGetNextChange(
    _In_ const NetInterfaceAddress_t* value,
    _In_ uint64_t                     now)
{
    uint64_t next = NET_TIME_NONE;

    if (value->State == NET_ADDRESS_TENTATIVE || value->State == NET_ADDRESS_INVALID) {
        return NET_TIME_NONE;
    }
    if (value->State == NET_ADDRESS_PREFERRED &&
        value->PreferredUntil != NET_TIME_NONE && value->PreferredUntil > now) {
        next = value->PreferredUntil;
    }
    if (value->ValidUntil != NET_TIME_NONE && value->ValidUntil > now && value->ValidUntil < next) {
        next = value->ValidUntil;
    }
    return next;
}

oserr_t
NetAddressTableCreate(
    _In_  NetInterfaceTable_t* interfaces,
    _In_  uint32_t             capacity,
    _Out_ NetAddressTable_t**  tableOut)
{
    NetAddressTable_t* table;
    oserr_t            oserr;

    if (interfaces == NULL || capacity == 0 || tableOut == NULL) {
        return OS_EINVALPARAMS;
    }

    table = calloc(1, sizeof(NetAddressTable_t));
    if (table == NULL) {
        ERROR("NET-ADDR: failed to allocate the address table");
        return OS_EOOM;
    }

    // The slot table logs why it could not be set up.
    oserr = NetSlotTableInit(&table->Slots, "address", capacity, sizeof(__AddressRecord_t));
    if (oserr != OS_EOK) {
        free(table);
        return oserr;
    }
    table->Records = table->Slots.Records;
    table->Interfaces = interfaces;
    *tableOut = table;
    return OS_EOK;
}

void
NetAddressTableDestroy(
    _In_ NetAddressTable_t* table)
{
    if (table == NULL) {
        return;
    }
    NetSlotTableDestroy(&table->Slots);
    free(table);
}

// Resolves a reference to its record. Stale references resolve to NULL.
static __AddressRecord_t*
__Resolve(
    _In_ NetAddressTable_t*     table,
    _In_ const NetAddressRef_t* ref)
{
    if (table == NULL || ref == NULL) {
        return NULL;
    }
    return NetSlotTableResolve(&table->Slots, ref->Slot, ref->Generation);
}

// The preferred lifetime ends no later than the valid one, and a valid lifetime
// that ends needs a preferred one that ends.
static bool
__LifetimesAreOrdered(
    _In_ uint64_t preferredUntil,
    _In_ uint64_t validUntil)
{
    if (preferredUntil == NET_TIME_NONE) {
        return validUntil == NET_TIME_NONE;
    }
    return validUntil == NET_TIME_NONE || preferredUntil <= validUntil;
}

// Checks the rules a new address must follow. It is a unicast address with a
// prefix that fits its family, it starts in a state that an address can be
// added in, and its lifetimes are ordered.
static bool
__ValueIsValid(
    _In_ const NetInterfaceAddress_t* value)
{
    if (!NetAddressIsValid(&value->Address) ||
        value->PrefixLength > NetAddressGetBits(value->Address.Family)) {
        return false;
    }
    if (NetAddressIsUnspecified(&value->Address) || NetAddressIsMulticast(&value->Address)) {
        return false;
    }
    if (value->State != NET_ADDRESS_TENTATIVE && value->State != NET_ADDRESS_PREFERRED &&
        value->State != NET_ADDRESS_DEPRECATED) {
        return false;
    }
    return __LifetimesAreOrdered(value->PreferredUntil, value->ValidUntil);
}

oserr_t
NetAddressTableAdd(
    _In_  NetAddressTable_t*           table,
    _In_  const NetInterfaceAddress_t* value,
    _Out_ NetAddressRef_t*             refOut)
{
    NetInterface_t     interface;
    NetAddress_t       address;
    __AddressRecord_t* record;
    NetAddressRef_t    self;
    uint32_t           i;
    oserr_t            oserr;

    if (table == NULL || value == NULL || refOut == NULL || !__ValueIsValid(value)) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInterfaceTableGet(table->Interfaces, &value->Interface, &interface);
    if (oserr != OS_EOK) {
        return oserr;
    }

    address = value->Address;
    oserr = NetAddressNormalizeZone(&address, interface.ZoneId);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The address must be new, and the slot is only taken once that is known.
    for (i = 0; i < table->Slots.Capacity; i++) {
        if (NetSlotTableIsUsed(&table->Slots, i) &&
            NetAddressEquals(&table->Records[i].Entry.Value.Address, &address)) {
            return OS_EEXISTS;
        }
    }

    oserr = NetSlotTableTake(&table->Slots, &self.Slot, &self.Generation);
    if (oserr != OS_EOK) {
        // OS_EBUSY: the table is full.
        return oserr;
    }

    table->Generation++;
    record = &table->Records[self.Slot];
    record->Sequence = table->NextSequence++;
    memset(&record->Entry, 0, sizeof(NetAddressEntry_t));
    record->Entry.Self = self;
    record->Entry.Value = *value;
    record->Entry.Value.Address = address;
    *refOut = self;
    return OS_EOK;
}

// Removes the address of a slot and gives the slot back to the table.
static void
__Free(
    _In_ NetAddressTable_t* table,
    _In_ uint32_t           slot)
{
    table->Generation++;
    memset(&table->Records[slot], 0, sizeof(__AddressRecord_t));
    NetSlotTableRelease(&table->Slots, slot);
}

oserr_t
NetAddressTableRemove(
    _In_ NetAddressTable_t*     table,
    _In_ const NetAddressRef_t* ref)
{
    if (__Resolve(table, ref) == NULL) {
        return OS_ENOENT;
    }
    __Free(table, ref->Slot);
    return OS_EOK;
}

uint32_t
NetAddressTableRemoveInterface(
    _In_ NetAddressTable_t*       table,
    _In_ const NetInterfaceRef_t* interfaceRef)
{
    uint32_t removed = 0;
    uint32_t i;

    for (i = 0; i < table->Slots.Capacity; i++) {
        const __AddressRecord_t* record = &table->Records[i];
        if (NetSlotTableIsUsed(&table->Slots, i) &&
            NetInterfaceRefEquals(&record->Entry.Value.Interface, interfaceRef)) {
            __Free(table, i);
            removed++;
        }
    }
    return removed;
}

oserr_t
NetAddressTableSetState(
    _In_ NetAddressTable_t*     table,
    _In_ const NetAddressRef_t* ref,
    _In_ enum NetAddressState   state)
{
    __AddressRecord_t* record = __Resolve(table, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (state < NET_ADDRESS_TENTATIVE || state > NET_ADDRESS_INVALID) {
        return OS_EINVALPARAMS;
    }
    table->Generation++;
    record->Entry.Value.State = state;
    return OS_EOK;
}

oserr_t
NetAddressTableSetLifetimes(
    _In_ NetAddressTable_t*     table,
    _In_ const NetAddressRef_t* ref,
    _In_ uint64_t               preferredUntil,
    _In_ uint64_t               validUntil)
{
    __AddressRecord_t* record = __Resolve(table, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (!__LifetimesAreOrdered(preferredUntil, validUntil)) {
        return OS_EINVALPARAMS;
    }
    table->Generation++;
    record->Entry.Value.PreferredUntil = preferredUntil;
    record->Entry.Value.ValidUntil = validUntil;
    return OS_EOK;
}

oserr_t
NetAddressTableGet(
    _In_  NetAddressTable_t*     table,
    _In_  const NetAddressRef_t* ref,
    _Out_ NetAddressEntry_t*     entryOut)
{
    __AddressRecord_t* record = __Resolve(table, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (entryOut == NULL) {
        return OS_EINVALPARAMS;
    }
    *entryOut = record->Entry;
    return OS_EOK;
}

// Returns the record of an address that is assigned to this host, or NULL.
// The whole address value is compared, so the zone must match too.
static const __AddressRecord_t*
__FindRecord(
    _In_ const NetAddressTable_t* table,
    _In_ const NetAddress_t*      address)
{
    uint32_t i;

    for (i = 0; i < table->Slots.Capacity; i++) {
        const __AddressRecord_t* record = &table->Records[i];
        if (NetSlotTableIsUsed(&table->Slots, i) &&
            NetAddressEquals(&record->Entry.Value.Address, address)) {
            return record;
        }
    }
    return NULL;
}

oserr_t
NetAddressTableFindLocal(
    _In_  NetAddressTable_t*  table,
    _In_  const NetAddress_t* address,
    _Out_ NetAddressEntry_t*  entryOut)
{
    const __AddressRecord_t* record;

    if (table == NULL || address == NULL || entryOut == NULL || !NetAddressIsValid(address)) {
        return OS_EINVALPARAMS;
    }
    record = __FindRecord(table, address);
    if (record == NULL) {
        return OS_ENOENT;
    }
    *entryOut = record->Entry;
    return OS_EOK;
}

bool
NetAddressTableIsAssignedTo(
    _In_ NetAddressTable_t*       table,
    _In_ const NetAddress_t*      address,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ uint64_t                 now)
{
    const __AddressRecord_t* record;

    // No record is the normal answer for the address of another host.
    record = __FindRecord(table, address);
    if (record == NULL) {
        return false;
    }
    return NetInterfaceRefEquals(&record->Entry.Value.Interface, interfaceRef) &&
           __IsUsableAt(&record->Entry.Value, now);
}

bool
NetAddressTableIsDirectedBroadcast(
    _In_ NetAddressTable_t*       table,
    _In_ const NetAddress_t*      address,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ uint64_t                 now)
{
    uint32_t i;

    if (address->Family != NET_FAMILY_IPV4) {
        return false;
    }
    for (i = 0; i < table->Slots.Capacity; i++) {
        const NetInterfaceAddress_t* value = &table->Records[i].Entry.Value;
        if (NetSlotTableIsUsed(&table->Slots, i) &&
            NetInterfaceRefEquals(&value->Interface, interfaceRef) &&
            NetAddressIsDirectedBroadcast(address, &value->Address, value->PrefixLength) &&
            __IsUsableAt(value, now)) {
            return true;
        }
    }
    return false;
}

uint64_t
NetAddressTableGetGeneration(
    _In_ NetAddressTable_t* table)
{
    return table->Generation;
}

// The number of leading bits that two addresses of one family share.
static uint32_t
__CommonPrefix(
    _In_ const NetAddress_t* a,
    _In_ const NetAddress_t* b)
{
    uint32_t bytes = NetAddressGetSize(a->Family);
    uint32_t common = 0;
    uint32_t i;

    for (i = 0; i < bytes; i++) {
        uint8_t difference = a->Bytes[i] ^ b->Bytes[i];
        if (difference == 0) {
            common += 8;
            continue;
        }
        while ((difference & 0x80) == 0) {
            common++;
            difference = (uint8_t)(difference << 1);
        }
        break;
    }
    return common;
}

// Tells if candidate is a better source than best for a destination.
static bool
__IsBetterSource(
    _In_ const __AddressRecord_t* candidate,
    _In_ const __AddressRecord_t* best,
    _In_ const NetAddress_t*      destination,
    _In_ uint64_t                 now)
{
    const NetAddress_t*  a = &candidate->Entry.Value.Address;
    const NetAddress_t*  b = &best->Entry.Value.Address;
    bool                 aSame = NetAddressEquals(a, destination);
    bool                 bSame = NetAddressEquals(b, destination);
    enum NetAddressScope aScope = NetAddressGetScope(a);
    enum NetAddressScope bScope = NetAddressGetScope(b);
    bool                 aDeprecated = NetAddressEntryGetEffectiveState(&candidate->Entry.Value, now) == NET_ADDRESS_DEPRECATED;
    bool                 bDeprecated = NetAddressEntryGetEffectiveState(&best->Entry.Value, now) == NET_ADDRESS_DEPRECATED;
    uint32_t             aCommon;
    uint32_t             bCommon;

    // Rule 1: the address of the destination itself.
    if (aSame != bSame) {
        return aSame;
    }
    // Rule 2: the smallest scope that still reaches the destination. Candidates
    // with a smaller scope than the destination were left out before.
    if (aScope != bScope) {
        return aScope < bScope;
    }
    // Rule 3: avoid deprecated addresses.
    if (aDeprecated != bDeprecated) {
        return !aDeprecated;
    }
    // Rule 8: the longest common prefix.
    aCommon = __CommonPrefix(a, destination);
    bCommon = __CommonPrefix(b, destination);
    if (aCommon != bCommon) {
        return aCommon > bCommon;
    }
    return candidate->Sequence < best->Sequence;
}

oserr_t
NetAddressTableSelectSource(
    _In_  NetAddressTable_t*       table,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _In_  const NetAddress_t*      destination,
    _In_  const NetAddress_t*      required,
    _In_  uint64_t                 now,
    _Out_ NetAddressEntry_t*       sourceOut)
{
    const __AddressRecord_t* best = NULL;
    enum NetAddressScope     destinationScope;
    uint32_t                 i;

    if (table == NULL || interfaceRef == NULL || destination == NULL || sourceOut == NULL ||
        !NetAddressIsValid(destination) || (required != NULL && !NetAddressIsValid(required))) {
        return OS_EINVALPARAMS;
    }
    destinationScope = NetAddressGetScope(destination);

    for (i = 0; i < table->Slots.Capacity; i++) {
        const __AddressRecord_t* record = &table->Records[i];
        if (!NetSlotTableIsUsed(&table->Slots, i) ||
            !NetInterfaceRefEquals(&record->Entry.Value.Interface, interfaceRef) ||
            record->Entry.Value.Address.Family != destination->Family) {
            continue;
        }
        if (!__IsUsableAt(&record->Entry.Value, now)) {
            continue;
        }
        if (required != NULL && !NetAddressEquals(&record->Entry.Value.Address, required)) {
            continue;
        }
        if (NetAddressGetScope(&record->Entry.Value.Address) < destinationScope) {
            continue;
        }
        if (best == NULL || __IsBetterSource(record, best, destination, now)) {
            best = record;
        }
    }
    if (best == NULL) {
        return OS_ENOENT;
    }
    *sourceOut = best->Entry;
    return OS_EOK;
}
