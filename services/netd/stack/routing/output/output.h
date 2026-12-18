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
 * IP output: the layer between the sender of an IP packet and the Ethernet
 * bridge.
 *
 * A sender hands over a payload and a destination as an output request. The
 * request keeps everything that is needed to choose again: the destination
 * with its zone, the source and interface the caller asked for, and the
 * payload itself. It stays alive through every wait, and a wait can end with
 * a different route, interface or source than the one it started with. The
 * bridge never sees a request. It hands out an adapter slot for one frame and
 * takes the finished frame back, and has no part in choosing, waiting or
 * rebuilding.
 *
 * Lifecycle of one request:
 *   1. Accept. The zone of the destination is resolved to an interface once
 *      (RFC 4007 section 7) and that interface stays pinned. The record, the
 *      payload bytes and the account limit are charged here, and given back
 *      exactly once when the request ends.
 *   2. Select. The interface, the next hop and the source address are chosen
 *      together (RFC 6724 section 4). Nothing is held outside the request
 *      yet.
 *   3. Neighbor. The link address of the next hop is resolved. A pending
 *      resolution parks the request until the neighbor module reports a change,
 *      or until the wait time is over.
 *   4. Build and send. The engine begins a frame on the binding of the
 *      choice, which gives it a transmit slot of the adapter. The frame is
 *      written straight into that slot: the builder of the address family
 *      appends the link and IP headers, then the transport segment follows.
 *      If the bridge has no room, the request parks until a transmit finishes.
 *      If the bridge refuses the frame because the binding is gone or cannot
 *      send, the request selects again, a bounded number of times. No slot is
 *      held while a request waits, and a frame that cannot be finished is
 *      aborted before the attempt returns.
 *   5. Commit. A frame that the bridge accepted is bound to the binding it was
 *      built for. The choice is committed at this point and the request waits
 *      for the transmit result. A result that says the frame never left (the
 *      binding was detached, replaced or not usable) voids the commit, and the
 *      request selects again, a bounded number of times. Any other result is
 *      final, because the adapter may have sent the frame, so it is never sent
 *      a second time.
 *
 * Payload from the sender's memory. A request with a Stash function has no
 * payload packet at submit. Its WriteSegment function appends the payload
 * from memory of the sender, for example a socket pipe, which saves copying
 * it into a packet first. The sender only keeps that memory until
 * NetOutputSubmit returns. If the first attempt commits the frame, nothing
 * else is needed. If the request has to wait or choose again instead, the
 * engine calls Stash once before NetOutputSubmit returns. Stash copies the
 * payload into a sealed packet, and from then on the request is an ordinary
 * one. A request that was committed without being stashed has no payload to
 * build its frame from again. A transmit result that says its frame never
 * left therefore ends it with that status, instead of choosing again. That
 * suits a transport that may lose datagrams, such as UDP.
 *
 * Threading: the engine is only used by the stack worker. It never reads a
 * clock, never waits, and has a fixed number of request records. The functions
 * of an attempt (the resolver, the path MTU function, the builder,
 * WriteSegment and the frame functions) and the Stash function of a request
 * run synchronously, and each gets the time of the attempt where it needs one. They
 * may submit independent requests, but must not run, quiesce or destroy this
 * engine, cancel the request being attempted, or report its transmit result
 * inline. The bridge reports that result in a later worker step. Completion
 * functions may submit or cancel independent requests, but must not run,
 * quiesce or destroy the engine that called them.
 */

#ifndef __NETD_OUTPUT_OUTPUT_H__
#define __NETD_OUTPUT_OUTPUT_H__

#include "../tables/address.h"
#include "../tables/route.h"
#include "../../base/packet/frame.h"
#include "../../base/packet/packet.h"
#include "../../base/util/scheduler.h"

/**
 * @brief Whether a target may be a broadcast. A broadcast reaches every host
 * of a link or a subnet, so a sender must ask for it (SO_BROADCAST for a
 * socket). Selection refuses a broadcast to a target that is DENIED with
 * OS_EPERMISSIONS.
 */
enum NetOutputBroadcast {
    NET_OUTPUT_BROADCAST_DENIED = 0,
    NET_OUTPUT_BROADCAST_ALLOWED
};

/**
 * @brief Who a frame reaches, which selection decides from the destination
 * and the chosen source address. A broadcast goes to the broadcast link
 * address, without asking the neighbor module for the destination.
 */
enum NetOutputDelivery {
    // One host, on the link or behind a gateway.
    NET_OUTPUT_DELIVERY_UNICAST = 0,
    // Every host on the link: 255.255.255.255.
    NET_OUTPUT_DELIVERY_LIMITED_BROADCAST,
    // Every host of the subnet of the source address, on the link: its
    // network bits and every host bit set (see NetAddressIsDirectedBroadcast).
    // A destination behind a gateway is never one, the router decides there.
    NET_OUTPUT_DELIVERY_DIRECTED_BROADCAST
};

/**
 * @brief Where a request wants to go and what it insists on. Accepting a
 * request fills in the interface and the zone, so a scoped destination always
 * leaves with both set.
 */
typedef struct NetOutputTarget {
    // ZoneId names the interface zone for IPv6 link-local unicast and
    // interface-local or link-local multicast. Such a destination requires a
    // zone or an explicit interface. Every other destination needs a zero
    // ZoneId.
    NetAddress_t            Destination;
    // Source is used as the source address if HasSource is set. Without it
    // the engine chooses an address of the interface. A limited broadcast
    // (255.255.255.255) that is pinned to an interface without an address
    // leaves from 0.0.0.0 instead, as RFC 1122 (3.2.1.3) allows while a host
    // learns its own address.
    bool                    HasSource;
    NetAddress_t            Source;
    // Interface limits the choice to one logical interface if HasInterface is
    // set, for example for a socket that is bound to a device.
    bool                    HasInterface;
    NetInterfaceRef_t       Interface;
    // DENIED unless the sender asked to reach every host (see
    // enum NetOutputBroadcast).
    enum NetOutputBroadcast Broadcast;
} NetOutputTarget_t;

/**
 * @brief The link address of a next hop and the generation of the neighbor entry
 * it came from. The neighbor module changes the generation whenever the entry
 * changes.
 */
typedef struct NetNeighbor {
    uint8_t  LinkAddress[NET_MAC_SIZE];
    uint64_t Generation;
} NetNeighbor_t;

/**
 * @brief The path MTU known for a destination, and the generation of that state.
 * It is kept apart from the interface MTU, since it changes for other reasons
 * (ICMP messages), and the lower of the two limits a frame.
 */
typedef struct NetPathMtu {
    uint32_t Mtu;
    uint64_t Generation;
} NetPathMtu_t;

/**
 * @brief What the engine chose for one attempt. The engine keeps no choice
 * between two attempts and selects again every time, so it never compares the
 * generations in here. They are for whoever holds on to a choice, such as a
 * caller of NetOutputQueryChoice, and wants to know later if the state behind
 * it changed.
 */
typedef struct NetOutputChoice {
    // The interface, the binding, the next hop, the interface MTU and the
    // table generations it was chosen from.
    NetPath_t              Path;
    // A broadcast or not, which also decides the link address.
    enum NetOutputDelivery Delivery;
    // The address that was chosen as source.
    NetAddressRef_t        SourceRef;
    NetAddress_t           Source;
    // The time at which the lifetimes of the source change what it is worth,
    // or NET_TIME_NONE.
    uint64_t               SourceChange;
    // The generation of the address table at the time of the choice.
    uint64_t               AddressGeneration;
    // Neighbor is only valid with HasNeighbor.
    bool                   HasNeighbor;
    NetNeighbor_t          Neighbor;
    // Zero when no path MTU state exists.
    uint32_t               PathMtu;
    // The generation that the path MTU function reported, or zero without
    // path MTU state.
    uint64_t               PathMtuGeneration;
    // The lowest of the interface and the path MTU.
    uint32_t               EffectiveMtu;
} NetOutputChoice_t;

/**
 * @brief Fragmentation policy carried to the IP builder. The engine checks the
 * datagram against the MTU and never fragments it. A later IP implementation
 * may apply the requested policy when it builds the datagram.
 */
enum NetOutputFragmentation {
    NET_OUTPUT_FRAGMENT_DEFAULT = 0,
    NET_OUTPUT_FRAGMENT_FORBID,
    NET_OUTPUT_FRAGMENT_ALLOW
};

/**
 * @brief IP header values for one request.
 */
typedef struct NetOutputIpAttributes {
    // Used as given, including zero.
    uint8_t                     HopLimit;
    // The IPv4 DS field or the IPv6 traffic class.
    uint8_t                     TrafficClass;
    // An IPv6 value of 20 bits. Must be zero for IPv4.
    uint32_t                    FlowLabel;
    enum NetOutputFragmentation Fragmentation;
} NetOutputIpAttributes_t;

/**
 * @brief What one attempt writes a frame from.
 */
typedef struct NetOutputFrameInput {
    // What the engine chose for this attempt, with the neighbor filled in.
    const NetOutputChoice_t* Choice;
    const NetAddress_t*      Destination;
    uint8_t                  Protocol;
    enum NetPacketClass      Class;
    NetOutputIpAttributes_t  Ip;
    // The payload of the request. It is only read, so it is the same for
    // every attempt. It is invalid while a request with a Stash function has
    // not been stashed. Such a request is only attempted without a payload
    // inside NetOutputSubmit, and WriteSegment then appends the payload from
    // the memory of the sender.
    NetPacketRef_t           Payload;
    // The number of bytes of the transport segment, which follows the IP
    // header: the payload, and the transport header if the request has a
    // WriteSegment function. The builder needs it for the length field of
    // the IP header.
    uint32_t                 SegmentLength;
} NetOutputFrameInput_t;

/**
 * @brief Appends the transport segment of a request to its frame: the
 * transport header for the chosen source and destination, and then the
 * payload (NetFrameAppendPacket). For a request with a Stash function whose
 * input->Payload is invalid, the payload comes from the memory of the sender
 * instead. The frame already holds the link and IP headers. The function must
 * append exactly input->SegmentLength bytes, and the payload stays as it is
 * for the next attempt.
 *
 * A checksum that covers an IP pseudo-header is handled here. The function
 * either writes the finished checksum, or writes the folded pseudo-header sum
 * into the checksum field and asks the adapter for the rest with
 * NetFrameSetChecksum. The offset of the transport header in the frame is
 * NetFrameGetLength at the time the function is called.
 *
 * @param now Time of the attempt, in monotonic nanoseconds.
 * @return OS_EOK, or an error, which ends the request. The engine aborts the
 *         frame on an error and on a length that differs from SegmentLength.
 */
typedef oserr_t (*NetOutputWriteSegment_t)(
    _In_    void*                        context,
    _In_    uint64_t                     now,
    _In_    NetPacketContext_t*          packets,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame);

/**
 * @brief Copies the payload of a request out of the memory of the sender into
 * a sealed data packet (NET_PACKET_CLASS_DATA). The engine calls it at most
 * once for a request, with WriteSegmentContext, before NetOutputSubmit
 * returns, and only when the first attempt left the request waiting or
 * choosing again. The engine takes the packet over. The function must not
 * call the engine.
 *
 * @param packets    The packet context of the engine.
 * @param payloadOut Receives the packet. It is invalid on entry.
 * @return OS_EOK, or an error, for example OS_EBUSY when the packet context
 *         has no room. On an error the request is dropped before
 *         NetOutputSubmit returns, which then returns the error, and no
 *         completion follows.
 */
typedef oserr_t (*NetOutputStash_t)(
    _In_  void*               context,
    _In_  NetPacketContext_t* packets,
    _Out_ NetPacketRef_t*     payloadOut);

/**
 * @brief Gives the link address of an on-link neighbor. It is only called for
 * paths with an adapter. The neighbor module of an address family sets it with
 * NetOutputSetResolver. Without it, frames of that family are built without a
 * link address.
 *
 * @param now Time of the attempt, in monotonic nanoseconds.
 * @return OS_EOK with the neighbor. OS_EINPROGRESS if it started resolving, in
 *         which case the neighbor module calls NetOutputNeighborChanged when
 *         there is news. OS_EBUSY if the module has no room to resolve right
 *         now, which ends the request with OS_EBUSY. Any other error if the
 *         neighbor cannot be reached, which ends the request with
 *         OS_EHOSTUNREACHABLE.
 */
typedef oserr_t (*NetOutputResolve_t)(
    _In_  void*                    context,
    _In_  uint64_t                 now,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _In_  const NetAddress_t*      nextHop,
    _Out_ NetNeighbor_t*           neighborOut);

/**
 * @brief Fills in the path MTU for the selected source and path to a
 * destination. Optional, set with NetOutputSetPathMtu.
 *
 * @return OS_EOK, OS_ENOENT if none is known, or another error that fails the
 *         request.
 */
typedef oserr_t (*NetOutputPathMtu_t)(
    _In_  void*                    context,
    _In_  uint64_t                 now,
    _In_  const NetAddress_t*      destination,
    _In_  const NetOutputChoice_t* choice,
    _Out_ NetPathMtu_t*            mtuOut);

/**
 * @brief Starts the frame for a choice. It appends the link header, with the
 * neighbor and the interface, and then the IP header with the chosen source,
 * to an empty frame. The IP module of an address family sets it with
 * NetOutputSetBuilder. A request for a family without a builder fails with
 * OS_ENOTSUPPORTED.
 *
 * The transport segment is appended after this function returns, and
 * input->SegmentLength says how long it will be. The function does not read
 * the payload. The frame has no frame check sequence (FCS) at the end. The
 * engine checks that the IP header and the segment together fit
 * Choice.EffectiveMtu.
 *
 * @param now               Time of the attempt, in monotonic nanoseconds.
 * @param frame             The empty frame in the adapter slot.
 * @param linkHeaderSizeOut Receives the number of bytes of link header at the
 *        start of the frame (14 for Ethernet II without tags), so the engine
 *        can find the IP packet without knowing the link framing.
 * @return OS_EOK, or an error, which ends the request. The engine aborts the
 *         frame then.
 */
typedef oserr_t (*NetOutputBuild_t)(
    _In_    void*                        context,
    _In_    uint64_t                     now,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame,
    _Out_   uint32_t*                    linkHeaderSizeOut);

/**
 * @brief Begins a frame in a transmit slot of the adapter behind a binding.
 * The core points it at NetBridgeTxBegin, which lists the statuses. The
 * engine acts on three of them: OS_EBUSY parks the request until there is
 * room, and OS_ENOENT or OS_ENOTCONNECTED say that the binding is gone or
 * cannot send, so the request chooses again. Nothing is held on failure.
 */
typedef oserr_t (*NetOutputBeginFrame_t)(
    _In_  void*                  context,
    _In_  const NetBindingRef_t* binding,
    _In_  enum NetPacketClass    packetClass,
    _Out_ NetFrame_t*            frameOut);

/**
 * @brief Hands the written frame to the adapter (NetBridgeTxCommit). The frame
 * has ended when this returns, whatever the status is. On success the cookie
 * must come back through NetOutputOnTransmitted. On failure it never does.
 * OS_ENOENT and OS_ENOTCONNECTED say that the frame never left, and the
 * request chooses again.
 */
typedef oserr_t (*NetOutputCommitFrame_t)(
    _In_    void*       context,
    _InOut_ NetFrame_t* frame,
    _In_    uint64_t    cookie);

/**
 * @brief Gives up a frame from the BeginFrame function (NetBridgeTxAbort).
 * Nothing is reported for it later.
 */
typedef oserr_t (*NetOutputAbortFrame_t)(
    _In_    void*       context,
    _InOut_ NetFrame_t* frame);

/**
 * @brief Limits of an engine and where its frames go. The resolver, the
 * builder and the path MTU function of an address family are set after the
 * engine was created (NetOutputSetResolver, NetOutputSetBuilder,
 * NetOutputSetPathMtu).
 */
typedef struct NetOutputConfig {
    // The number of request records.
    uint32_t               MaxRequests;
    // The payload bytes that all live requests may hold together.
    uint32_t               MaxBytes;
    // The part of MaxRequests and MaxBytes that is reserved for control
    // packets. Data may only use the remainder, and control may only use the
    // reserve. Both must be zero to disable control requests, or both nonzero
    // and smaller than the total.
    uint32_t               ControlRequests;
    uint32_t               ControlBytes;
    // Limits the requests of one account (for example one socket), separately
    // for each packet class. Zero means no limit.
    uint32_t               MaxPerAccount;
    // How often a committed choice may be voided before the request fails.
    uint32_t               MaxReselections;
    // The longest a request waits for a neighbor or for room in the bridge,
    // counted again after a voided commit.
    uint64_t               WaitNanoseconds;
    // The delay before a request that found the bridge full is tried again if
    // no transmit has finished by then.
    uint64_t               RetryNanoseconds;
    // How a frame is begun, committed and aborted, with FrameContext as the
    // context of all three. All three are required.
    NetOutputBeginFrame_t  BeginFrame;
    NetOutputCommitFrame_t CommitFrame;
    NetOutputAbortFrame_t  AbortFrame;
    void*                  FrameContext;
} NetOutputConfig_t;

/**
 * @brief The end of a request, reported once. Status is OS_EOK if the bridge
 * reported that the device finished reading the frame, which does not mean the
 * peer got it. The payload has been released when this runs, and the function
 * may submit new requests. It runs on the worker and must not block.
 */
typedef void (*NetOutputCompletion_t)(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status);

/**
 * @brief One request.
 */
typedef struct NetOutputRequest {
    // A sender that must keep its local address sets Target.HasSource, so a
    // retry cannot move the request to another source. ICMP does this for an
    // echo reply. A connected transport would do the same for the address of
    // its connection, once one exists.
    NetOutputTarget_t       Target;
    uint8_t                 Protocol;
    NetOutputIpAttributes_t Ip;
    // Runs for each attempt, after the link and IP headers are in the frame,
    // and appends the transport segment. Without it the payload is the
    // complete segment, and the engine appends it. WriteSegmentContext stays
    // valid until completion.
    NetOutputWriteSegment_t WriteSegment;
    void*                   WriteSegmentContext;
    // The number of bytes that WriteSegment appends. It must be nonzero with
    // WriteSegment, and is not read without it.
    uint32_t                SegmentLength;
    // Set for a request whose payload stays in the memory of the sender
    // until it has to wait (see NetOutputStash_t and the lifecycle above).
    // NetOutputSubmit then takes no payload packet. It requires WriteSegment.
    // Such a request is a data request, and SegmentLength is what its bytes
    // are charged.
    NetOutputStash_t        Stash;
    // What the limits are charged to, or zero for nothing.
    uint64_t                Account;
    // Required. CompletionContext stays valid until completion, including the
    // wait for an actual transmit result after cancellation of a committed
    // frame.
    NetOutputCompletion_t   Completion;
    void*                   CompletionContext;
    // Handed back to the completion function.
    uint64_t                Cookie;
} NetOutputRequest_t;

typedef struct NetOutputStats {
    uint64_t Accepted;
    uint64_t Refused;
    uint64_t Committed;
    // Commits that a transmit result voided, because the frame never left.
    uint64_t CommitsVoided;
    // Frames that the bridge refused because the binding was gone or could
    // not send, after which the request chose again.
    uint64_t FramesRefused;
    // Frames that were begun and then given up, because the builder or
    // WriteSegment failed or the frame did not pass a check.
    uint64_t FramesAborted;
    uint64_t NeighborWaits;
    uint64_t CapacityWaits;
    uint64_t Reselections;
    uint64_t TimedOut;
    // Payloads that Stash copied out of the memory of their sender, because
    // the request had to wait or choose again.
    uint64_t Stashed;
    // Results that said a frame never left, for a request that was committed
    // without a stashed payload. Such a request cannot build its frame again,
    // so it ends with the status of the result.
    uint64_t UnsentWithoutPayload;
    uint64_t Completed;
    uint64_t StaleResults;
    uint32_t LiveRequests;
    uint32_t LiveBytes;
    uint32_t ControlLiveRequests;
    uint32_t ControlLiveBytes;
} NetOutputStats_t;

typedef struct NetOutput NetOutput_t;

/**
 * @brief Identifies one request in its engine. Generation zero is invalid.
 * The generation changes before a completed slot is reused.
 */
typedef struct NetOutputRef {
    uint32_t Slot;
    uint32_t Generation;
} NetOutputRef_t;

#define NET_OUTPUT_REF_INVALID ((NetOutputRef_t) { 0, 0 })

/**
 * @return true if the reference is not NULL and has a generation. It may
 *         still be stale, which only the engine can tell.
 */
static inline bool
NetOutputRefIsValid(
    _In_ const NetOutputRef_t* ref)
{
    return ref != NULL && ref->Generation != 0;
}

/**
 * @brief Allocates an engine.
 *
 * @param packets Packet context of the payloads. Must outlive the engine.
 * @return OS_EOK, OS_EINVALPARAMS (zero limits, Transmit is missing) or
 *         OS_EOOM.
 */
__EXTERN oserr_t
NetOutputCreate(
    _In_  NetInterfaceTable_t*     interfaces,
    _In_  NetRouteTable_t*         routes,
    _In_  NetAddressTable_t*       addresses,
    _In_  NetPacketContext_t*      packets,
    _In_  const NetOutputConfig_t* config,
    _Out_ NetOutput_t**            outputOut);

/**
 * @brief Frees an engine.
 *
 * @return OS_EOK, or OS_EBUSY while a request is alive.
 */
__EXTERN oserr_t
NetOutputDestroy(
    _In_ NetOutput_t* output);

/**
 * @brief Sets the function that resolves neighbors of one address family, for
 * example ARP for NET_FAMILY_IPV4. The module that implements it calls this
 * when it is created. Worker thread only.
 *
 * @param context Passed to the function on every call. It must stay valid
 *        until the engine is destroyed.
 * @return OS_EOK, OS_EINVALPARAMS for an unknown family or a missing function,
 *         or OS_EEXISTS if the family has a resolver.
 */
__EXTERN oserr_t
NetOutputSetResolver(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family,
    _In_ NetOutputResolve_t    resolve,
    _In_ void*                 context);

/**
 * @brief Sets the function that builds the frames of one address family. See
 * NetOutputSetResolver for the rules.
 */
__EXTERN oserr_t
NetOutputSetBuilder(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family,
    _In_ NetOutputBuild_t      build,
    _In_ void*                 context);

/**
 * @brief Sets the function that knows the path MTU of one address family. See
 * NetOutputSetResolver for the rules.
 */
__EXTERN oserr_t
NetOutputSetPathMtu(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family,
    _In_ NetOutputPathMtu_t    pathMtu,
    _In_ void*                 context);

/**
 * @brief Resolves a target and chooses its source, path and effective MTU using
 * the same policy as submission. No neighbor lookup or packet construction is
 * performed. The result is a snapshot and a later attempt selects again.
 * It is meant for a transport, which needs EffectiveMtu to size its segments
 * before it submits them. No transport exists yet, so only tests call it.
 */
__EXTERN oserr_t
NetOutputQueryChoice(
    _In_  NetOutput_t*             output,
    _In_  const NetOutputTarget_t* target,
    _In_  uint64_t                 now,
    _Out_ NetOutputChoice_t*       choiceOut);

/**
 * @brief Accepts a request and makes the first attempt at once. On success the
 * engine holds the payload and clears the reference of the caller, and the
 * completion function reports the end exactly once. On failure the payload stays
 * with the caller and no completion follows.
 *
 * A request with a Stash function passes no payload. Its WriteSegment and
 * Stash functions read the memory of the sender only until this returns.
 *
 * @param payload Sealed transport payload, without IP or link headers, or
 *        NULL for a request with a Stash function.
 * @param refOut Optional request reference for cancellation. Receives an
 *        invalid reference on failure. Only use it with this engine.
 * @return OS_EOK if the request was accepted, whether it was sent, committed or
 *         is waiting. Otherwise OS_EINVALPARAMS for a bad request or payload,
 *         OS_ENOTCONNECTED if the engine is quiesced, OS_EBUSY if a record or a
 *         limit is used up or the resolver has no room, OS_ENETUNREACH without
 *         a route, OS_ENOENT (no such zone or interface, a source that is not
 *         assigned, or a payload that was released already), OS_EPERMISSIONS
 *         for a broadcast that the target does not allow,
 *         OS_EHOSTUNREACHABLE if no route leaves through a usable interface or
 *         the resolver cannot reach the neighbor, OS_EMSGSIZE if the datagram
 *         does not fit the MTU (fragmentation is not done here),
 *         OS_ENOTSUPPORTED for an interface without an adapter or an address
 *         family without a builder, or the error of the builder, of
 *         WriteSegment or of the frame functions, or of Stash.
 */
__EXTERN oserr_t
NetOutputSubmit(
    _In_    NetOutput_t*              output,
    _In_    const NetOutputRequest_t* request,
    _InOut_ NetPacketRef_t*           payload,
    _In_    uint64_t                  now,
    _Out_   NetOutputRef_t*           refOut);

/**
 * @brief Cancels a request. A waiting request ends synchronously with
 * OS_ECANCELLED. A committed frame must still report its actual transmit result,
 * and is never selected again after cancellation.
 *
 * @return OS_EOK for a cancelled wait, OS_EINPROGRESS for a committed frame,
 *         OS_ENOENT for a stale reference or OS_EINVALPARAMS for bad arguments.
 */
__EXTERN oserr_t
NetOutputCancel(
    _In_ NetOutput_t*          output,
    _In_ const NetOutputRef_t* ref);

/**
 * @brief Reports the result of a frame that the CommitFrame function took. A
 * result that says the frame never left, with OS_ENOENT or OS_ENOTCONNECTED, lets
 * the request choose again. Any other result ends it. A cookie that matches no
 * committed request is counted and ignored.
 */
__EXTERN void
NetOutputOnTransmitted(
    _In_ NetOutput_t* output,
    _In_ uint64_t     cookie,
    _In_ oserr_t      status,
    _In_ uint64_t     now);

/**
 * @brief Tells the engine that the neighbor state of an interface changed, so
 * requests that wait for a neighbor try again.
 *
 * @param interfaceRef The interface, or NULL if every interface is affected.
 */
__EXTERN void
NetOutputNeighborChanged(
    _In_ NetOutput_t*             output,
    _In_ const NetInterfaceRef_t* interfaceRef);

/**
 * @brief Fills in the work source of the engine, with the engine as its
 * context (see util/scheduler.h). A waiting request is ready when a table it
 * was chosen from has changed, when it was woken, or when a time has passed
 * (the retry time, the end of the wait or a change of the source lifetime). One
 * item handles one ready request: the oldest of its packet class, with control
 * and data taking turns when both have a ready request. The deadline of the
 * source is the
 * earliest time at which a waiting request becomes ready. The quota and
 * DeadlineEndsPass are left for the caller to set.
 */
__EXTERN void
NetOutputGetWorkSource(
    _In_  NetOutput_t*          output,
    _Out_ NetSchedulerSource_t* sourceOut);

/**
 * @brief Stops accepting requests and ends every request that is not committed
 * with OS_ECANCELLED. Committed requests end with the result of the bridge and
 * never choose again.
 */
__EXTERN void
NetOutputQuiesce(
    _In_ NetOutput_t* output);

/**
 * @return true if no request is alive.
 */
__EXTERN bool
NetOutputIsIdle(
    _In_ NetOutput_t* output);

/**
 * @brief Copies out the counters of the engine, with the live fields filled in
 * from the requests that are live now.
 */
__EXTERN void
NetOutputGetStats(
    _In_  NetOutput_t*      output,
    _Out_ NetOutputStats_t* statsOut);

#endif //!__NETD_OUTPUT_OUTPUT_H__
