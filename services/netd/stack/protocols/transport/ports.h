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
 * The port table of a transport protocol.
 *
 * UDP and TCP find the socket of a received segment by its addresses and
 * ports. This table keeps those values. Each transport protocol creates its own
 * table, so the protocol number is not part of what is compared. The table
 * works the same for IPv4 and IPv6, and it compares the zones of scoped
 * addresses. It has nothing to do with the port entries of the bridge, which
 * are the ports of the network adapters.
 *
 * One entry holds:
 *   - A kind, which says how the entry holds its local port (see below).
 *   - A local address. The unspecified address of a family (0.0.0.0 or ::) is
 *     the wildcard: the entry then stands for every local address of that
 *     family, and only of that family. An IPv6 wildcard does not cover IPv4.
 *   - A local port.
 *   - The remote address and port, for an entry that has a peer.
 *   - A socket key. The table stores it and never reads it. The transport
 *     uses it to find the state of its socket.
 * Ports are in host byte order. Port 0 is never stored.
 *
 * The kinds of entries:
 *   BOUND      No remote side. An unconnected UDP socket or a TCP listener.
 *   CONNECTED  Has a remote side, set by a connect or by an active TCP
 *              open. The entry holds its local address and port like a bind
 *              does, so no other socket can bind them while it exists.
 *   ACCEPTED   A connection that a TCP listener accepted. It shares the local
 *              address and port of its listener, so it stops no bind.
 * A CONNECTED or ACCEPTED entry always has a specific local address. The
 * transport picks it as the source address of the connection, and a connect
 * narrows a wildcard entry to that address.
 *
 * An address that needs a zone (NetAddressNeedsZone) must carry it here,
 * because a received segment always has the zone of its interface. So
 * fe80::1 on zone 1 and fe80::1 on zone 2 are two different addresses.
 *
 * Conflict rules. The table refuses an entry that would conflict with one it
 * already has. Two entries can only conflict when they have the same local
 * port and the same address family. There is no SO_REUSEADDR or SO_REUSEPORT
 * yet.
 *   - Two BOUND or CONNECTED entries, in any mix, conflict when their local
 *     addresses are equal, or when one of them is the wildcard.
 *   - ACCEPTED entries are left out of the rule above. This is how they share
 *     the port of their listener.
 *   - Two entries that both have a remote side (CONNECTED or ACCEPTED)
 *     conflict when the whole 4-tuple is equal: local address, local port,
 *     remote address and remote port.
 * So two outgoing connections from one address never share a local port,
 * while the connections that one listener accepted all do.
 *
 * Ephemeral ports. A BOUND or CONNECTED entry that is added with local port 0
 * gets a free port from the ephemeral range of the configuration. A port is
 * free when the new entry, with its kind, would not conflict with any entry
 * under the rules above. An active open therefore skips every port that a bind
 * or another connection holds on its address. An ACCEPTED entry always names
 * the port of its listener. The search starts at a random port of the range
 * and goes up one port at a time. At the end of the range it wraps around, so
 * each port is tried once (algorithm 1 of RFC 6056). The random numbers come from a function in the configuration,
 * which lets host tests make them predictable. The production caller must
 * hand in a real random source. Otherwise other hosts can guess the ports of
 * new connections.
 *
 * Lookup of received segments. The destination of the segment is the local
 * side and its source is the remote side. The most specific entry wins:
 *   1. A CONNECTED or ACCEPTED entry with the same 4-tuple.
 *   2. A BOUND entry whose local address is the destination address.
 *   3. A BOUND entry on the wildcard of the family.
 * With the conflict rules above, rules 2 and 3 never both find an entry. The
 * order is kept for when reuse options allow both.
 *
 * Speed. Every entry sits in a bucket picked by its local port. There are as
 * many buckets as the capacity rounded up to a power of two, and never more
 * than 65536, one per port number. A lookup or a conflict check reads only the
 * bucket of its port. The weak spot is a busy server port: all of its
 * connections share one bucket, and a lookup then walks them one by one. A
 * hash over the whole 4-tuple of the entries with a remote side can fix that
 * later without changing the functions below.
 *
 * Nothing here takes a lock. Only the stack worker may call these functions.
 */

#ifndef __NETD_TRANSPORT_PORTS_H__
#define __NETD_TRANSPORT_PORTS_H__

#include "../../base/types/netaddr.h"
#include "../../base/util/random.h"

// The ports that IANA sets aside for dynamic and private use (RFC 6335). They
// are the default ephemeral range of a table.
#define NET_PORT_EPHEMERAL_FIRST 49152
#define NET_PORT_EPHEMERAL_LAST  65535

/**
 * @brief Identifies one entry of a port table. The generation makes the
 * reference stale when the entry is removed. A zero generation is invalid.
 */
typedef struct NetPortRef {
    uint32_t Slot;
    uint64_t Generation;
} NetPortRef_t;

#define NET_PORT_REF_INVALID ((NetPortRef_t) { 0, 0 })

/**
 * @return true if the reference has a generation. It may still be stale,
 *         which only the table can tell.
 */
static inline bool
NetPortRefIsValid(
    _In_ const NetPortRef_t* ref)
{
    return ref->Generation != 0;
}

/**
 * @brief How an entry holds its local port. The description at the top of
 * this file explains each kind and its conflict rules. NET_PORT_NONE is the
 * value of a zeroed entry and is never stored.
 */
enum NetPortKind {
    NET_PORT_NONE = 0,
    NET_PORT_BOUND,
    NET_PORT_CONNECTED,
    NET_PORT_ACCEPTED
};

/**
 * @brief The addresses and ports of one entry, or of one received segment.
 * Local is this host and remote is the peer. A BOUND entry has
 * RemoteAddress.Family NET_FAMILY_NONE and RemotePort zero.
 */
typedef struct NetPortTuple {
    NetAddress_t LocalAddress;
    uint16_t     LocalPort;
    NetAddress_t RemoteAddress;
    uint16_t     RemotePort;
} NetPortTuple_t;

/**
 * @brief A value copy of one entry.
 */
typedef struct NetPortEntry {
    NetPortRef_t     Self;
    enum NetPortKind Kind;
    NetPortTuple_t   Tuple;
    // The value given to NetPortTableAdd. The table never reads it.
    uint64_t         SocketKey;
} NetPortEntry_t;

/**
 * @brief Sizes and the random source of a table.
 */
typedef struct NetPortConfig {
    // What the table is for, for example "udp". Only used in log messages.
    // The string must stay valid for as long as the table exists.
    const char*   Name;
    // Maximum number of entries the table can hold. Must be nonzero and below
    // NET_SLOT_NONE (util/slot.h).
    uint32_t      Capacity;
    // The ephemeral range, both ends included. EphemeralFirst must be nonzero
    // and no larger than EphemeralLast.
    uint16_t      EphemeralFirst;
    uint16_t      EphemeralLast;
    // Required. Called with RandomContext once for every ephemeral port
    // search.
    NetRandomFn_t Random;
    void*         RandomContext;
} NetPortConfig_t;

/**
 * @brief Counters of a table. Conflicts counts the adds and connects that were
 * refused because an entry already had their port or 4-tuple. Exhausted counts
 * the adds that asked for an ephemeral port when every port of the range was
 * taken. Full counts the adds that found the table full. Entries is the number
 * of entries at the time of the call.
 */
typedef struct NetPortStats {
    uint64_t Conflicts;
    uint64_t Exhausted;
    uint64_t Full;
    uint32_t Entries;
} NetPortStats_t;

typedef struct NetPortTable NetPortTable_t;

/**
 * @brief Allocates an empty table.
 *
 * @param config   Sizes and the random source. The table keeps a copy.
 * @param tableOut Receives the table.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, a missing Name or
 *         Random, a capacity of zero or NET_SLOT_NONE and above, an
 *         EphemeralFirst of zero or an EphemeralFirst above EphemeralLast, or
 *         OS_EOOM. Nothing is allocated on failure.
 */
__EXTERN oserr_t
NetPortTableCreate(
    _In_  const NetPortConfig_t* config,
    _Out_ NetPortTable_t**       tableOut);

/**
 * @brief Frees a table and every entry in it. Entries that were copied out
 * stay valid as values. A NULL table is ignored.
 */
__EXTERN void
NetPortTableDestroy(
    _In_ NetPortTable_t* table);

/**
 * @brief Adds an entry. A BOUND entry binds a local address and port, for an
 * unconnected UDP socket or a TCP listener. A CONNECTED entry is for an active
 * TCP open, or a UDP socket that connects before it binds. An ACCEPTED entry
 * is a connection that a TCP listener accepted.
 *
 * @param kind      Kind of the new entry.
 * @param tuple     Addresses and ports of the new entry. LocalPort 0 asks for
 *                  an ephemeral port, which only BOUND and CONNECTED entries
 *                  may do. A BOUND entry may have the wildcard as its local
 *                  address. Its RemoteAddress has the family NET_FAMILY_NONE
 *                  and its RemotePort is zero. The other kinds have a
 *                  specified local address, a specified RemoteAddress of the
 *                  same family and a nonzero RemotePort.
 * @param socketKey Stored in the entry for the transport.
 * @param entryOut  Receives a copy of the new entry, with its reference and
 *                  the ephemeral port that was picked.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, an unknown kind or a
 *         tuple that breaks the rules above (a malformed address, a scoped
 *         address without its zone), OS_EBUSY if the table is full, or
 *         OS_EADDRINUSE if the requested port conflicts with an existing entry
 *         or if every port in the ephemeral range is in use. Exhausted in the
 *         counters tells the two apart. The table is unchanged on failure.
 */
__EXTERN oserr_t
NetPortTableAdd(
    _In_  NetPortTable_t*       table,
    _In_  enum NetPortKind      kind,
    _In_  const NetPortTuple_t* tuple,
    _In_  uint64_t              socketKey,
    _Out_ NetPortEntry_t*       entryOut);

/**
 * @brief Connects an entry to a peer, as a UDP connect does. A BOUND entry
 * becomes CONNECTED, and a CONNECTED entry may be connected again to another
 * peer. An ACCEPTED entry cannot be connected. The entry keeps its local port.
 * Narrows a wildcard local address to localAddress. For an entry already bound
 * to a specific local address, localAddress must match it. The updated entry
 * is checked against the conflict rules like a new CONNECTED entry.
 *
 * @param ref           Entry to connect.
 * @param localAddress  The source address the transport selected for the
 *                      peer. Must be a specified address of the family of the
 *                      entry.
 * @param remoteAddress Address of the peer. Must be a specified address of
 *                      the family of the entry.
 * @param remotePort    Port of the peer. Must be nonzero.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, an ACCEPTED entry or
 *         an address that breaks the rules above, OS_ENOENT if the reference
 *         is stale, or OS_EADDRINUSE if the changed entry would conflict with
 *         another entry. The entry is unchanged on failure.
 */
__EXTERN oserr_t
NetPortTableConnect(
    _In_ NetPortTable_t*     table,
    _In_ const NetPortRef_t* ref,
    _In_ const NetAddress_t* localAddress,
    _In_ const NetAddress_t* remoteAddress,
    _In_ uint16_t            remotePort);

/**
 * @brief Removes an entry. Its references turn stale, and its port is free for
 * new entries at once.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT if the
 *         reference is stale.
 */
__EXTERN oserr_t
NetPortTableRemove(
    _In_ NetPortTable_t*     table,
    _In_ const NetPortRef_t* ref);

/**
 * @brief Copies out the entry that a reference names.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT if the
 *         reference is stale.
 */
__EXTERN oserr_t
NetPortTableGet(
    _In_  NetPortTable_t*     table,
    _In_  const NetPortRef_t* ref,
    _Out_ NetPortEntry_t*     entryOut);

/**
 * @brief Finds the entry that a received segment belongs to, by the order in
 * the description at the top of this file.
 *
 * @param received LocalAddress and LocalPort are the destination of the
 *                 segment, and RemoteAddress and RemotePort its source.
 *                 LocalAddress must be a specified address. RemoteAddress
 *                 must have the same family and may be unspecified, which no
 *                 entry with a remote side matches. Scoped addresses carry the zone of
 *                 the interface the segment arrived on. A local port of zero
 *                 matches no entry, and a remote port of zero matches no
 *                 entry with a remote side.
 * @param entryOut Receives a copy of the entry.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or an address that
 *         breaks the rules above, or OS_ENOENT if no entry matches.
 */
__EXTERN oserr_t
NetPortTableLookup(
    _In_  NetPortTable_t*       table,
    _In_  const NetPortTuple_t* received,
    _Out_ NetPortEntry_t*       entryOut);

/**
 * @brief Copies out the counters of a table.
 *
 * @return OS_EOK, or OS_EINVALPARAMS for a missing argument.
 */
__EXTERN oserr_t
NetPortTableGetStats(
    _In_  NetPortTable_t* table,
    _Out_ NetPortStats_t* statsOut);

#endif //!__NETD_TRANSPORT_PORTS_H__
