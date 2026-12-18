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
 * the tests of the engine include this header. It holds the engine, its request
 * records and the helpers that one engine file needs from another.
 *
 * The engine is split into three source files that share this header:
 *   output.c          The request records, the waits and the public functions.
 *   output-attempt.c  One attempt to send a request.
 *   output-select.c   Path and source selection, with the path MTU. Keeps no
 *                     state.
 * output.h holds the lifecycle of a request and the rules of each operation.
 */

#ifndef __NETD_OUTPUT_OUTPUT_PRIVATE_H__
#define __NETD_OUTPUT_OUTPUT_PRIVATE_H__

#include "output.h"
#include "../../base/util/slot.h"

/**
 * The life of one request record. Submit takes a FREE record and makes the
 * first attempt at once. An attempt moves the request to one of the two
 * waits or to COMMITTED (see NetOutputAttempt). An attempt that fails ends
 * the request, which makes the record FREE again with a new generation.
 *
 *   FREE -> CHOOSING -> WAIT_NEIGHBOR or WAIT_CAPACITY -> (next attempt)
 *                    -> CHOOSING                   (the bridge refused the frame)
 *                    -> COMMITTED -> FREE          (transmit result)
 *                                 -> CHOOSING      (the frame never left)
 *                                 -> COMMITTED_CANCELLED -> FREE
 *   FREE -> RETIRED                                (generations used up)
 */
enum NetOutputRecordState {
    // The record holds no request and the next submit can take it. This is
    // zero, so a cleared record is free.
    NET_OUTPUT_RECORD_FREE = 0,
    // The link address of the next hop is being resolved. The request tries
    // again when the neighbor module reports a change.
    NET_OUTPUT_RECORD_WAIT_NEIGHBOR,
    // The bridge had no room for the frame. The request tries again when a
    // transmit finishes or the retry time has passed.
    NET_OUTPUT_RECORD_WAIT_CAPACITY,
    // The request has no choice it can use and chooses as soon as it runs. A
    // new request starts here. A request whose commit was voided, or whose
    // frame the bridge refused, comes back here.
    NET_OUTPUT_RECORD_CHOOSING,
    // The bridge has the frame and the request waits for the transmit result.
    NET_OUTPUT_RECORD_COMMITTED,
    // The request was cancelled while the bridge had the frame. It still waits
    // for the transmit result, ends with it, and never chooses again.
    NET_OUTPUT_RECORD_COMMITTED_CANCELLED,
    // The generation was used up. The record is never used again, because a
    // wrapped generation could make an old result match a new request.
    NET_OUTPUT_RECORD_RETIRED
};

/**
 * @brief One request record.
 */
typedef struct NetOutputRecord {
    enum NetOutputRecordState State;
    // At most 31 bits, so it fits in a transmit cookie (output.c).
    uint32_t                  Generation;
    // The next FREE record, while this one is on the free list.
    uint32_t                  NextFree;
    // The request as it was submitted, with the zones of its target resolved.
    NetOutputRequest_t        Request;
    // Payload, Class and PayloadLength describe the payload the engine holds
    // for the request. PayloadLength is what the request is charged. For a
    // request with a Stash function that is its segment length, and Payload
    // stays invalid until the payload is stashed, or for good if the first
    // attempt committed the frame.
    NetPacketRef_t            Payload;
    enum NetPacketClass       Class;
    uint32_t                  PayloadLength;
    // The length of the transport segment of the request: SegmentLength of
    // the request if it has a WriteSegment function, and the payload length
    // otherwise.
    uint32_t                  SegmentLength;
    // The order of submission.
    uint64_t                  Sequence;
    // The time at which a wait gives up.
    uint64_t                  Deadline;
    // The number of voided commits.
    uint32_t                  Reselections;

    // Set when the request parks. The request is ready again when one of the
    // tables changed, when it is woken, or at one of the times.
    // Woken is an independent flag next to the state. A woken request still
    // waits for the same thing, and the kind of wait decides how it ends if
    // its time is up.
    bool                      Woken;
    uint64_t                  RetryAt;
    uint64_t                  SourceChange;
    uint64_t                  ParkedRoutes;
    uint64_t                  ParkedInterfaces;
    uint64_t                  ParkedAddresses;
    NetInterfaceRef_t         WaitInterface;

    // What the last attempt chose.
    NetOutputChoice_t         Choice;
} NetOutputRecord_t;

// Whether the engine takes new requests. An engine never leaves QUIESCED.
enum NetOutputEngineState {
    NET_OUTPUT_ENGINE_ACCEPTING = 0,
    NET_OUTPUT_ENGINE_QUIESCED
};

// The functions of one address family, each with its own context. A function
// that nobody set is NULL.
typedef struct NetOutputFamilyFunctions {
    NetOutputResolve_t Resolve;
    void*              ResolveContext;
    NetOutputBuild_t   Build;
    void*              BuildContext;
    NetOutputPathMtu_t PathMtu;
    void*              PathMtuContext;
} NetOutputFamilyFunctions_t;

// The address families that can have functions: IPv4 and IPv6.
#define NET_OUTPUT_FAMILY_COUNT 2

// What the live requests of an engine hold now.
typedef struct NetOutputLiveUsage {
    // Every live request and the bytes of its payload.
    uint32_t Requests;
    uint32_t Bytes;
    // The part of Requests and Bytes that belongs to control packets, so data
    // is the difference of the two.
    uint32_t ControlRequests;
    uint32_t ControlBytes;
} NetOutputLiveUsage_t;

struct NetOutput {
    NetInterfaceTable_t*       Interfaces;
    NetRouteTable_t*           Routes;
    NetAddressTable_t*         Addresses;
    NetPacketContext_t*        Packets;
    NetOutputConfig_t          Config;
    NetOutputFamilyFunctions_t Families[NET_OUTPUT_FAMILY_COUNT];
    // MaxRequests records. The slot of a request is its index in this array.
    NetOutputRecord_t*         Records;
    // The FREE records, linked through their NextFree field. The records are
    // not a NetSlotTable_t, because a record has more states than free and
    // used, and its generation must fit the 31 bits it has in a transmit
    // cookie. The engine advances the generation itself (output.c) and only
    // uses the free list of util/slot.h.
    NetSlotFreeList_t          FreeRecords;
    uint64_t                   NextSequence;
    // The class of the request that the work source handled last. When
    // requests of both classes are ready, the other class goes next.
    enum NetPacketClass        LastRunClass;
    enum NetOutputEngineState  State;
    // What the live requests hold. The limits of submit, the idle check and
    // the destroy check work with these counts.
    NetOutputLiveUsage_t       Live;
    // The event counters. The four live fields of this structure stay zero
    // here. NetOutputGetStats fills them in from Live.
    NetOutputStats_t           Stats;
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
 * that is pinned to an interface and insists on no source, when that
 * interface has no address that fits. RFC 1122 (3.2.1.3) allows this source
 * while a host learns its own address. The route of such a target is the
 * 255.255.255.255/32 route that the stack adds with the interface.
 *
 * The choice tells if the destination is a broadcast (see
 * enum NetOutputDelivery). A broadcast to a target whose Broadcast is not
 * ALLOWED is refused.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a malformed target, OS_ENOENT if no route
 *         matches or a source that the target insists on is not assigned,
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
 * target the way a request is accepted: a scoped destination or source names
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

/**
 * @brief Internal to the engine (output-attempt.c). Makes one attempt to send
 * the request in a slot: choose, resolve the neighbor, begin a frame, write it
 * and commit it. The payload stays with the request whatever happens, and no
 * frame is left open.
 *
 * An attempt that does not fail moves the request itself. The request is
 * COMMITTED if the bridge took the frame, parked in WAIT_NEIGHBOR or
 * WAIT_CAPACITY if it has to wait (see NetOutputPark), and CHOOSING if the
 * bridge refused the frame and the request chooses again. A failed attempt
 * leaves the state as it was, and the caller ends the request.
 *
 * @param slot Slot of a live request.
 * @return OS_EOK if the request lives on, or the reason it cannot be sent.
 */
oserr_t
NetOutputAttempt(
    _In_ NetOutput_t* output,
    _In_ uint32_t     slot,
    _In_ uint64_t     now);

/**
 * @brief Internal to the engine (output.c). Parks a request that has to wait
 * for a neighbor or for room in the bridge, and counts the wait. The request
 * remembers the state of the tables and of its choice, so the work source can
 * tell when it is ready again.
 *
 * @param state NET_OUTPUT_RECORD_WAIT_NEIGHBOR or NET_OUTPUT_RECORD_WAIT_CAPACITY.
 */
void
NetOutputPark(
    _In_ NetOutput_t*              output,
    _In_ NetOutputRecord_t*        record,
    _In_ enum NetOutputRecordState state,
    _In_ uint64_t                  now);

/**
 * @brief Internal to the engine (output.c). Lets a request choose again
 * after the bridge refused its frame, at the begin or at the commit, with a
 * status that says the frame never left: the binding it was built for is gone (OS_ENOENT) or cannot send
 * (OS_ENOTCONNECTED). The request moves to CHOOSING with a new wait time, and
 * the reselection is counted against MaxReselections.
 *
 * @param slot   Slot of the request that is being attempted.
 * @param status The status the frame function returned.
 * @return true if the request lives on and chooses again. false if the
 *         status is another one, the engine is quiesced or the request has
 *         used up its reselections. The request is unchanged then, and the
 *         attempt fails with the status.
 */
bool
NetOutputChooseAgainAfterRefusal(
    _In_ NetOutput_t* output,
    _In_ uint32_t     slot,
    _In_ oserr_t      status,
    _In_ uint64_t     now);

/**
 * @brief Internal to the engine (output.c). Reads the class and the length of
 * a packet and checks that it is sealed. Submit uses it for the payload.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a packet that is still being built, or
 *         the error of the packet layer for a reference that names no packet.
 *         That is OS_ENOENT for a packet that is gone and OS_EINVALPARAMS for
 *         a reference that was never valid here.
 */
oserr_t
NetOutputInspectPacket(
    _In_  NetOutput_t*          output,
    _In_  const NetPacketRef_t* packet,
    _Out_ enum NetPacketClass*  classOut,
    _Out_ uint32_t*             lengthOut);

/**
 * @brief Internal to the engine (output.c). Makes the cookie that the
 * CommitFrame function gets for a request. The bridge hands it back with the
 * transmit result,
 * and NetOutputOnTransmitted finds the request from it.
 */
uint64_t
NetOutputMakeTxCookie(
    _In_ const NetOutputRecord_t* record,
    _In_ uint32_t                 slot);

#endif //!__NETD_OUTPUT_OUTPUT_PRIVATE_H__
