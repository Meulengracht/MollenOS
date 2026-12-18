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
 * Static route table and path selection.
 *
 * The table is bounded and allocated during setup. It is only changed by the
 * stack worker. Lookups return value copies, so no caller ever holds a pointer
 * into mutable configuration.
 *
 * A route says which interface a destination is reached through. A path is a
 * route whose interface can send frames now, together with the MTU and the
 * adapter binding of that interface.
 */

#ifndef __NETD_TABLES_ROUTE_H__
#define __NETD_TABLES_ROUTE_H__

#include "interface.h"
#include "../../base/types/netaddr.h"

/**
 * @brief One static route.
 */
typedef struct NetRoute {
    // Matched on its first PrefixLength bits, and the remaining bits must be
    // zero. A route only matches addresses with the same ZoneId.
    NetAddress_t      Destination;
    uint8_t           PrefixLength;
    NetInterfaceRef_t Interface;
    // Without a next hop the destination is directly reachable on the
    // interface.
    bool              HasNextHop;
    NetAddress_t      NextHop;
    uint32_t          Metric;
} NetRoute_t;

/**
 * @brief The result of a route lookup, copied out of the table.
 */
typedef struct NetRouteResult {
    NetInterfaceRef_t Interface;
    bool              HasNextHop;
    NetAddress_t      NextHop;
    uint32_t          Metric;
    // The route table generation at lookup time. Pending work compares it with
    // NetRouteTableGetGeneration before building a frame, to notice changes.
    uint64_t          ConfigGeneration;
} NetRouteResult_t;

typedef struct NetRouteTable NetRouteTable_t;

/**
 * @brief Allocates a route table that holds at most capacity routes.
 *
 * @param interfaces Interface table used to validate route interfaces. Must
 *        outlive the route table.
 * @param capacity Number of route slots. Must be nonzero.
 * @param tableOut Receives the table on success.
 * @return OS_EOK on success, OS_EINVALPARAMS or OS_EOOM on failure.
 */
__EXTERN oserr_t
NetRouteTableCreate(
    _In_  NetInterfaceTable_t* interfaces,
    _In_  uint32_t             capacity,
    _Out_ NetRouteTable_t**    tableOut);

/**
 * @brief Frees a route table and every route in it. Paths and lookup results
 *        that were copied out stay valid as values. A NULL table is ignored.
 */
__EXTERN void
NetRouteTableDestroy(
    _In_ NetRouteTable_t* table);

/**
 * @brief Adds a route.
 * Scoped destination and next-hop zones must match the live interface. A zero
 * zone is filled from that interface. IPv4 and global IPv6 zones must be zero.
 *
 * @return OS_EOK on success, OS_EINVALPARAMS for a malformed route (unknown
 *         family, prefix longer than the address, host bits set, next hop of
 *         another family or an invalid zone), OS_ENOENT if the interface is
 *         stale, OS_EEXISTS if a route with the same destination, prefix,
 *         interface and metric is present, or OS_EBUSY if the table is full.
 *         Unchanged on failure.
 */
__EXTERN oserr_t
NetRouteTableAdd(
    _In_ NetRouteTable_t*  table,
    _In_ const NetRoute_t* route);

/**
 * @brief Removes the route that has the same destination, prefix, interface and
 *        metric as route. Uses the same zone normalization as NetRouteTableAdd.
 *
 * @return OS_EOK on success, OS_EINVALPARAMS for a malformed route or zone,
 *         or OS_ENOENT if the interface is stale or there is no such route.
 *         Unchanged on failure.
 */
__EXTERN oserr_t
NetRouteTableRemove(
    _In_ NetRouteTable_t*  table,
    _In_ const NetRoute_t* route);

/**
 * @brief Removes every route that uses an interface. Call it when an interface
 *        is removed. The table generation changes if any route was removed.
 *
 * @return The number of removed routes.
 */
__EXTERN uint32_t
NetRouteTableRemoveInterface(
    _In_ NetRouteTable_t*         table,
    _In_ const NetInterfaceRef_t* ref);

/**
 * @brief Finds the best route for a destination. The longest matching prefix
 * wins, then the lowest metric, then the route that was added first. Routes
 * whose interface has become stale are ignored. Neighbor discovery is not
 * performed and no link address is returned.
 *
 * @param destination Address to look up. Must have a known family.
 * @param resultOut Receives a copy of the result on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for a malformed destination or
 *         OS_ENOENT if no route matches.
 */
__EXTERN oserr_t
NetRouteTableLookup(
    _In_  NetRouteTable_t*    table,
    _In_  const NetAddress_t* destination,
    _Out_ NetRouteResult_t*   resultOut);

/**
 * @return The current generation of the table. It changes on every successful
 *         add or remove.
 */
__EXTERN uint64_t
NetRouteTableGetGeneration(
    _In_ NetRouteTable_t* table);

/**
 * @brief A usable way to a destination, for the IP layer. Unlike a raw route
 * lookup it only offers an interface that frames can leave through now
 * (administratively up, carrier up, adapter running), and tells its MTU.
 *
 * A path has no source address. NetOutputSelectChoice (output/output-select.c)
 * picks the path and the source together, with NetPathSelectFiltered, so they
 * always agree.
 */
typedef struct NetPath {
    NetInterfaceRef_t Interface;
    // The adapter attachment the path was chosen for, which a frame is sent
    // with. It stays zero for an interface without an adapter.
    NetBindingRef_t   Binding;
    bool              HasNextHop;
    NetAddress_t      NextHop;
    uint32_t          Metric;
    // The MTU of the interface.
    uint32_t          Mtu;
    // ConfigGeneration and InterfaceGeneration describe the state the path
    // was chosen from. NetPathIsCurrent tells if either has changed since.
    uint64_t          ConfigGeneration;
    uint64_t          InterfaceGeneration;
} NetPath_t;

/**
 * @brief Chooses the best usable route for a destination. The longest matching
 * prefix wins among routes whose interface is usable, then the lowest metric,
 * then the route added first. A route through an interface that is down never
 * hides a usable route with a shorter prefix.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a malformed destination, OS_ENETUNREACH
 *         if no route matches, or OS_EHOSTUNREACHABLE if routes match but none of
 *         their interfaces is usable.
 */
__EXTERN oserr_t
NetPathSelect(
    _In_  NetRouteTable_t*    table,
    _In_  const NetAddress_t* destination,
    _Out_ NetPath_t*          pathOut);

/**
 * @brief Tells if a route may be used. It is called with the interface of every
 * route that matches and is usable, and the route is skipped when it returns
 * false.
 */
typedef bool (*NetPathFilter_t)(
    _In_ void*                 context,
    _In_ const NetInterface_t* interface);

/**
 * @brief NetPathSelect with a filter. A route that the filter refuses never hides
 * a worse route that it accepts, the same as a route through a down interface.
 * A NULL filter accepts everything. The errors are those of NetPathSelect, and
 * OS_EHOSTUNREACHABLE also covers routes that were all refused by the filter.
 */
__EXTERN oserr_t
NetPathSelectFiltered(
    _In_  NetRouteTable_t*    table,
    _In_  const NetAddress_t* destination,
    _In_  NetPathFilter_t     filter,
    _In_  void*               filterContext,
    _Out_ NetPath_t*          pathOut);

/**
 * @return true if neither the routes nor the interface state have changed since
 *         the path was selected. Work that waits on a neighbor or a timer checks
 *         this before it uses a path again, and selects a new one if it is false.
 */
__EXTERN bool
NetPathIsCurrent(
    _In_ NetRouteTable_t* table,
    _In_ const NetPath_t* path);

#endif //!__NETD_TABLES_ROUTE_H__
