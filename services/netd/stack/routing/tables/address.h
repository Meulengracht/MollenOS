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
 * Interface addresses and source address selection.
 *
 * The table is bounded and allocated during setup. It is only changed by the
 * stack worker. An address belongs to one logical interface, so it stays when
 * the driver of the interface is replaced, and it is dropped with the interface.
 * Lookups return value copies.
 *
 * Source selection follows RFC 6724 section 4 and 5 in a reduced form. The
 * outgoing interface is chosen together with the source, because the candidates
 * are the addresses of that interface (see output/output.h).
 */

#ifndef __NETD_TABLES_ADDRESS_H__
#define __NETD_TABLES_ADDRESS_H__

#include "interface.h"
#include "../../base/types/netaddr.h"
#include "../../base/util/nettime.h"

/**
 * @brief The state of an address. A tentative address is still being checked
 * for duplicates and is not used as a source. A preferred address is used
 * freely, a deprecated one only when nothing better fits, and an invalid one
 * not at all.
 */
enum NetAddressState {
    NET_ADDRESS_NONE = 0,
    NET_ADDRESS_TENTATIVE,
    NET_ADDRESS_PREFERRED,
    NET_ADDRESS_DEPRECATED,
    NET_ADDRESS_INVALID
};

/**
 * @brief Identifies one address entry. The generation makes the reference stale
 * when the entry is removed. A zero generation is invalid.
 */
typedef struct NetAddressRef {
    uint32_t Slot;
    uint64_t Generation;
} NetAddressRef_t;

/**
 * @brief The values of an address entry.
 */
typedef struct NetInterfaceAddress {
    // Address.ZoneId is the zone of the interface for a link scope IPv6
    // address (zero means the zone of Interface), and zero for every other
    // address.
    NetAddress_t         Address;
    // The length of the on-link prefix. It may be the full address length.
    uint8_t              PrefixLength;
    NetInterfaceRef_t    Interface;
    enum NetAddressState State;
    // The lifetimes are absolute monotonic times, or NET_TIME_NONE for
    // forever. An address that is preferred becomes deprecated at
    // PreferredUntil and invalid at ValidUntil, without anyone changing the
    // entry.
    uint64_t             PreferredUntil;
    uint64_t             ValidUntil;
} NetInterfaceAddress_t;

/**
 * @brief A value copy of one address entry.
 */
typedef struct NetAddressEntry {
    NetAddressRef_t       Self;
    NetInterfaceAddress_t Value;
} NetAddressEntry_t;

/**
 * @return The state of an address at time now, with the lifetimes applied.
 */
__EXTERN enum NetAddressState
NetAddressEntryGetEffectiveState(
    _In_ const NetInterfaceAddress_t* value,
    _In_ uint64_t                     now);

/**
 * @return The first time after now at which the effective state of an address
 *         changes because of its lifetimes, or NET_TIME_NONE.
 */
__EXTERN uint64_t
NetAddressEntryGetNextChange(
    _In_ const NetInterfaceAddress_t* value,
    _In_ uint64_t                     now);

typedef struct NetAddressTable NetAddressTable_t;

/**
 * @brief Allocates a table that holds at most capacity addresses.
 *
 * @param interfaces Interface table used to validate address interfaces. Must
 *        outlive the address table.
 * @return OS_EOK, OS_EINVALPARAMS or OS_EOOM.
 */
__EXTERN oserr_t
NetAddressTableCreate(
    _In_  NetInterfaceTable_t* interfaces,
    _In_  uint32_t             capacity,
    _Out_ NetAddressTable_t**  tableOut);

/**
 * @brief Frees an address table and every address in it. Entries that were
 *        copied out stay valid as values. A NULL table is ignored.
 */
__EXTERN void
NetAddressTableDestroy(
    _In_ NetAddressTable_t* table);

/**
 * @brief Adds an address to an interface.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a malformed address (unknown family, bytes
 *         beyond the family size, prefix longer than the address, unspecified or
 *         multicast address, a zone on an address without link scope or a zone
 *         that is not the one of the interface, an initial state of none or
 *         invalid, or preferred lifetime after the valid one), OS_ENOENT if the
 *         interface is stale, OS_EEXISTS if the address (with its zone) is on
 *         any interface already, OS_EBUSY if the table is full. Unchanged on
 *         failure.
 */
__EXTERN oserr_t
NetAddressTableAdd(
    _In_  NetAddressTable_t*          table,
    _In_  const NetInterfaceAddress_t* value,
    _Out_ NetAddressRef_t*            refOut);

/**
 * @return OS_EOK, or OS_ENOENT if the reference is stale.
 */
__EXTERN oserr_t
NetAddressTableRemove(
    _In_ NetAddressTable_t*     table,
    _In_ const NetAddressRef_t* ref);

/**
 * @brief Removes every address of an interface. Call it when the interface is
 *        removed. Returns the number of removed addresses.
 */
__EXTERN uint32_t
NetAddressTableRemoveInterface(
    _In_ NetAddressTable_t*       table,
    _In_ const NetInterfaceRef_t* interfaceRef);

/**
 * @brief Changes the state, for example when duplicate detection finishes.
 *
 * @return OS_EOK, OS_EINVALPARAMS for the state none, or OS_ENOENT if the
 *         reference is stale.
 */
__EXTERN oserr_t
NetAddressTableSetState(
    _In_ NetAddressTable_t*     table,
    _In_ const NetAddressRef_t* ref,
    _In_ enum NetAddressState   state);

/**
 * @brief Changes the lifetimes, for example when a router advertisement
 * refreshes them.
 *
 * @return OS_EOK, OS_EINVALPARAMS if the preferred lifetime ends after the valid
 *         one, or OS_ENOENT if the reference is stale.
 */
__EXTERN oserr_t
NetAddressTableSetLifetimes(
    _In_ NetAddressTable_t*     table,
    _In_ const NetAddressRef_t* ref,
    _In_ uint64_t               preferredUntil,
    _In_ uint64_t               validUntil);

/**
 * @brief Copies out the entry that a reference names.
 *
 * @return OS_EOK, OS_ENOENT if the reference is stale, or OS_EINVALPARAMS for
 *         a missing entryOut.
 */
__EXTERN oserr_t
NetAddressTableGet(
    _In_  NetAddressTable_t*     table,
    _In_  const NetAddressRef_t* ref,
    _Out_ NetAddressEntry_t*     entryOut);

/**
 * @brief Finds the entry of an address that is assigned to this host. The zone
 * must match, so the same link-local address of two interfaces is two entries.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a malformed address or OS_ENOENT.
 */
__EXTERN oserr_t
NetAddressTableFindLocal(
    _In_  NetAddressTable_t*  table,
    _In_  const NetAddress_t* address,
    _Out_ NetAddressEntry_t*  entryOut);

/**
 * @brief Tells if an address is assigned to one interface and may be used at
 * time now. An address may be used while its state is preferred or
 * deprecated, with the lifetimes applied (see
 * NetAddressEntryGetEffectiveState). The zone must match as in
 * NetAddressTableFindLocal. A protocol asks this before it accepts a packet
 * for an address, or answers for one.
 *
 * @param address Address to look for. It need not be assigned to anyone.
 * @param interfaceRef Interface the address must be assigned to.
 * @return true if the address is assigned to the interface and may be used.
 */
__EXTERN bool
NetAddressTableIsAssignedTo(
    _In_ NetAddressTable_t*       table,
    _In_ const NetAddress_t*      address,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ uint64_t                 now);

/**
 * @brief Tells if an address is the directed broadcast of the subnet of an
 * IPv4 address that is assigned to one interface and may be used at time now
 * (see NetAddressIsDirectedBroadcast). IPv4 asks this for a received packet
 * only after NetAddressTableIsAssignedTo said no, so a packet for an address
 * of this host never pays for it. The table is walked once.
 *
 * @param address Destination of the packet.
 * @param interfaceRef Interface the packet arrived on.
 * @return true if the address is the directed broadcast of such a subnet.
 */
__EXTERN bool
NetAddressTableIsDirectedBroadcast(
    _In_ NetAddressTable_t*       table,
    _In_ const NetAddress_t*      address,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ uint64_t                 now);

/**
 * @return The generation of the table. It changes on every add, remove, state
 *         change and lifetime change. A lifetime that runs out changes nothing
 *         here, which is what NetAddressEntryGetNextChange is for.
 */
__EXTERN uint64_t
NetAddressTableGetGeneration(
    _In_ NetAddressTable_t* table);

/**
 * @brief Chooses the source address for a destination from the addresses of one
 * interface.
 *
 * A candidate has the family of the destination, is preferred or deprecated at
 * time now, and has at least the scope of the destination, so a link scope
 * address is never offered for a global destination, not even a required one.
 * If required is given, only that address is a candidate, which is how a socket
 * that is bound to an address keeps it. Among the candidates these rules apply in order (RFC 6724
 * section 5):
 *   1. An address equal to the destination.
 *   2. The smallest scope that is still large enough for the destination.
 *   3. A preferred address over a deprecated one.
 *   8. The longest common prefix with the destination.
 * The address that was added first wins a tie.
 *
 * @param interfaceRef Interface whose addresses are the candidates.
 * @param required Address the source must be, or NULL.
 * @return OS_EOK, OS_EINVALPARAMS for a malformed destination or OS_ENOENT if
 *         no candidate fits.
 */
__EXTERN oserr_t
NetAddressTableSelectSource(
    _In_  NetAddressTable_t*       table,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _In_  const NetAddress_t*      destination,
    _In_  const NetAddress_t*      required,
    _In_  uint64_t                 now,
    _Out_ NetAddressEntry_t*       sourceOut);

#endif //!__NETD_TABLES_ADDRESS_H__
