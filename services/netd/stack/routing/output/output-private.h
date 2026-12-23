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
 * Internal declarations of the IP output engine. Only the output*.c files and
 * the tests of the engine include this header. It holds the engine and the
 * helpers that one engine file needs from another.
 *
 * The engine is split into three source files that share this header:
 *   output.c         Creating and setting up the engine, the query for a choice,
 *                    quiesce and the counters.
 *   output-send.c    NetOutputSend, and the frames that wait for a neighbor.
 *   output-select.c  Path and source selection, with the path MTU. Keeps no
 *                    state.
 * output.h describes a send and the rules of each operation.
 */

#ifndef __NETD_OUTPUT_OUTPUT_PRIVATE_H__
#define __NETD_OUTPUT_OUTPUT_PRIVATE_H__

#include "output.h"
#include "neighbor.h"

// Whether the engine takes packets. An engine never leaves QUIESCED.
enum NetOutputEngineState {
    NET_OUTPUT_ENGINE_ACCEPTING = 0,
    NET_OUTPUT_ENGINE_QUIESCED
};

#ifdef NET_CORE_TEST_HOOKS
// Whether the engine is running the completion function of a packet. Only the
// host tests have this, to check that such a function does not send.
enum NetOutputCompletionState {
    NET_OUTPUT_COMPLETION_IDLE = 0,
    NET_OUTPUT_COMPLETION_RUNNING
};
#endif

// The functions of one address family, each with its own context, and its
// neighbor cache. What nobody set is NULL.
typedef struct NetOutputFamilyFunctions {
    NetNeighborCache_t* Neighbors;
    NetOutputBuild_t    Build;
    void*               BuildContext;
    NetOutputPathMtu_t  PathMtu;
    void*               PathMtuContext;
} NetOutputFamilyFunctions_t;

// The address families that can have functions: IPv4 and IPv6.
#define NET_OUTPUT_FAMILY_COUNT 2

struct NetOutput {
    NetInterfaceTable_t*       Interfaces;
    NetRouteTable_t*           Routes;
    NetAddressTable_t*         Addresses;
    NetPacketContext_t*        Packets;
    NetOutputConfig_t          Config;
    NetOutputFamilyFunctions_t Families[NET_OUTPUT_FAMILY_COUNT];
    enum NetOutputEngineState  State;
    NetOutputStats_t           Stats;
#ifdef NET_CORE_TEST_HOOKS
    enum NetOutputCompletionState CompletionState;
#endif
};

/**
 * @brief Finds the functions of an address family.
 *
 * @return The functions, or NULL for a family that cannot have any.
 */
static inline NetOutputFamilyFunctions_t*
NetOutputGetFamilyFunctions(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family)
{
    if (family != NET_FAMILY_IPV4 && family != NET_FAMILY_IPV6) {
        return NULL;
    }
    return &output->Families[family - NET_FAMILY_IPV4];
}

/**
 * @brief Internal to the engine (output-select.c). Chooses the interface, the
 * next hop and the source address for a target, together (RFC 6724 section
 * 4). The routes are ranked as in NetPathSelect, and a route is only usable
 * when the interface it leaves through has an address that can be the source.
 * The source is chosen among the addresses of that same interface, so the two
 * always agree. A source or interface that the target insists on restricts the
 * choice. The target must already have its zone resolved (see
 * NetOutputResolveTarget). Neighbor and path MTU are not part of this choice.
 *
 * One target may leave from 0.0.0.0: a limited broadcast (255.255.255.255)
 * that is pinned to an interface and insists on no source. It does so when that
 * interface has no address that fits, or always if its UnspecifiedSource is
 * REQUIRED. RFC 1122 (3.2.1.3) allows this source while a host learns its own
 * address. The route of such a target is the 255.255.255.255/32 route that the
 * stack adds with the interface.
 *
 * The choice tells if the destination is a broadcast (see
 * enum NetOutputDelivery). A broadcast to a target whose Broadcast is not
 * ALLOWED is refused.
 *
 * A loopback address (127.0.0.0/8 or ::1) never leaves the host. A target with
 * one as its destination, or as the source it insists on, is refused before the
 * routes are read, with the status of a destination without a route.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a malformed target or one that requires
 *         0.0.0.0 and may not leave from it, OS_ENETUNREACH if no route matches
 *         or the target names a loopback address, OS_ENOENT if a source that
 *         the target insists on is not assigned,
 *         OS_EPERMISSIONS for a broadcast that the target does not allow, or
 *         OS_EHOSTUNREACHABLE if routes match but none leaves through an
 *         interface that is usable and has a source for this destination.
 */
oserr_t
NetOutputSelectChoice(
    _In_  NetRouteTable_t*         routes,
    _In_  NetAddressTable_t*       addresses,
    _In_  const NetOutputTarget_t* target,
    _In_  uint64_t                 now,
    _Out_ NetOutputChoice_t*       choiceOut);

/**
 * @brief Internal to the engine (output-select.c). Resolves the zones of a
 * target before anything is chosen: a scoped destination or source names
 * its interface by zone, the interface is pinned, and the zone of every such
 * address is filled in. A zone that points at another interface than the
 * pinned one is refused.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a malformed address, a zone on an address
 *         that does not need one, a scoped address without a zone or interface,
 *         or zones that disagree, or OS_ENOENT if the zone or interface does not
 *         exist.
 */
oserr_t
NetOutputResolveTarget(
    _In_    NetInterfaceTable_t* interfaces,
    _InOut_ NetOutputTarget_t*   target);

/**
 * @brief Internal to the engine (output-select.c). Chooses the path and the
 * source for a target and applies the path MTU that the path MTU function of
 * the address family knows. The zones of the target must be resolved.
 *
 * @return OS_EOK with the choice, the error of NetOutputSelectChoice, or the
 *         error of the function. The choice is unchanged on failure.
 */
oserr_t
NetOutputSelectChoiceWithMtu(
    _In_  NetOutput_t*             output,
    _In_  const NetOutputTarget_t* target,
    _In_  uint64_t                 now,
    _Out_ NetOutputChoice_t*       choiceOut);

#endif //!__NETD_OUTPUT_OUTPUT_PRIVATE_H__
