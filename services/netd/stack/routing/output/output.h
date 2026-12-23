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
 * bridge. A protocol such as UDP or TCP sends a packet with NetOutputSend.
 *
 * What one call does:
 *   1. Resolve the zone. A scoped destination names its interface by zone
 *      (RFC 4007 section 7), and the packet only leaves through that interface.
 *   2. Choose. The interface, the next hop and the source address are chosen
 *      together (RFC 6724 section 4), and the segment must fit the MTU.
 *   3. Look up the link address of the next hop in the neighbor cache
 *      (neighbor.h).
 *   4. Write the frame. The builder of the address family appends the link and
 *      IP headers, and the WriteSegment function of the packet appends the
 *      transport header and the payload. The payload comes straight from the
 *      memory of the sender, for example a socket pipe, and is not read after
 *      the call.
 *   5. Hand the frame to the bridge.
 *
 * How the call ends:
 *   - The bridge has the frame. It was written straight into a transmit slot of
 *     the adapter.
 *   - The link address of the next hop is not known yet. The finished frame is
 *     kept in a packet block on the neighbor entry. It leaves when the answer
 *     arrives, with the route and the header values it was built with.
 *   - There is no room. The sender keeps its data and tries again later.
 *   - The packet cannot be sent, and the status says why.
 * The output engine (NetOutput_t) keeps nothing of a packet. It holds the
 * tables, the functions of each address family and counters.
 *
 * The completion of a packet travels with it, first in the neighbor cache and
 * then in the transmit record of the bridge. It runs once if the call took the
 * packet, and never if it did not.
 *
 * Threading: the engine is only used by the stack worker. It never reads a
 * clock and never waits. The functions it calls during a send (the path MTU
 * function, the builder, WriteSegment and the frame functions) must not call
 * NetOutputSend, and must not quiesce or destroy the engine. The same goes for
 * completion functions (see NetOutputPacketCompletion_t).
 */

#ifndef __NETD_OUTPUT_OUTPUT_H__
#define __NETD_OUTPUT_OUTPUT_H__

#include "../tables/address.h"
#include "../tables/route.h"
#include "../../base/packet/frame.h"
#include "../../base/packet/packet.h"

// The neighbor cache. neighbor.h defines it and includes this header.
struct NetNeighborCache;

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
 * @brief When a target leaves from the unspecified address 0.0.0.0. RFC 1122
 * (3.2.1.3) allows that source only while a host learns its own address. Only
 * a limited broadcast (255.255.255.255) that names its interface and no source
 * may use it, whatever the value is.
 */
enum NetOutputUnspecifiedSource {
    // Only if the interface has no address that can be the source.
    NET_OUTPUT_UNSPECIFIED_SOURCE_FALLBACK = 0,
    // Always, also if the interface has an address. A DHCP client needs this
    // while it checks if its old address is still right. Selection refuses a
    // target that may not use 0.0.0.0 with OS_EINVALPARAMS.
    NET_OUTPUT_UNSPECIFIED_SOURCE_REQUIRED
};

/**
 * @brief Who a frame reaches, which selection decides from the destination
 * and the chosen source address. A broadcast goes to the broadcast link
 * address, without asking the neighbor cache for the destination.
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
 * @brief Where a packet wants to go and what it insists on. NetOutputSend works
 * on a copy with the interface and the zone filled in, so a scoped destination
 * always leaves with both set.
 */
typedef struct NetOutputTarget {
    // ZoneId names the interface zone for IPv6 link-local unicast and
    // interface-local or link-local multicast. Such a destination requires a
    // zone or an explicit interface. Every other destination needs a zero
    // ZoneId.
    NetAddress_t                    Destination;
    // Source is used as the source address if HasSource is set. Without it
    // the engine chooses an address of the interface, or 0.0.0.0 (see
    // UnspecifiedSource).
    bool                            HasSource;
    NetAddress_t                    Source;
    // FALLBACK unless the sender must leave from 0.0.0.0 (see
    // enum NetOutputUnspecifiedSource).
    enum NetOutputUnspecifiedSource UnspecifiedSource;
    // Interface limits the choice to one logical interface if HasInterface is
    // set, for example for a socket that is bound to a device.
    bool                            HasInterface;
    NetInterfaceRef_t               Interface;
    // DENIED unless the sender asked to reach every host (see
    // enum NetOutputBroadcast).
    enum NetOutputBroadcast         Broadcast;
} NetOutputTarget_t;

/**
 * @brief The link address of a next hop and the generation of the neighbor entry
 * it came from. The neighbor cache changes the generation whenever the entry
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
 * @brief What the engine chose for one packet. The engine keeps no choice and
 * selects again for every packet, so it never compares the generations in here.
 * They are for whoever holds on to a choice, such as a caller of
 * NetOutputQueryChoice, and wants to know later if the state behind it changed.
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
 * @brief IP header values for one packet.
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
 * @brief What a frame is written from.
 */
typedef struct NetOutputFrameInput {
    // What the engine chose for this packet, with the neighbor filled in. The
    // link address is zero while it is being asked for.
    const NetOutputChoice_t* Choice;
    const NetAddress_t*      Destination;
    uint8_t                  Protocol;
    NetOutputIpAttributes_t  Ip;
    // The number of bytes of the transport segment, which follows the IP
    // header: the transport header and the payload. The builder needs it for
    // the length field of the IP header.
    uint32_t                 SegmentLength;
} NetOutputFrameInput_t;

/**
 * @brief Appends the transport segment of a packet to its frame: the transport
 * header for the chosen source and destination, and then the payload. The frame
 * already holds the link and IP headers. The function must append exactly
 * input->SegmentLength bytes.
 *
 * A checksum that covers an IP pseudo-header is handled here. The function
 * either writes the finished checksum, or writes the folded pseudo-header sum
 * into the checksum field and asks the adapter for the rest with
 * NetFrameSetChecksum. The offset of the transport header in the frame is
 * NetFrameGetLength at the time the function is called.
 *
 * @param now     Time of the send, in monotonic nanoseconds.
 * @param packets The packet context of the engine, for a payload that is in a
 *        packet (NetFrameAppendPacket).
 * @return OS_EOK, or an error, which fails the send. The engine gives the frame
 *         up on an error and on a length that differs from SegmentLength.
 */
typedef oserr_t (*NetOutputWriteSegment_t)(
    _In_    void*                        context,
    _In_    uint64_t                     now,
    _In_    NetPacketContext_t*          packets,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame);

/**
 * @brief Fills in the path MTU for the selected source and path to a
 * destination. Optional, set with NetOutputSetPathMtu.
 *
 * @return OS_EOK, OS_ENOENT if none is known, or another error that fails the
 *         send.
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
 * NetOutputSetBuilder. A packet for a family without a builder fails with
 * OS_ENOTSUPPORTED.
 *
 * The transport segment is appended after this function returns, and
 * input->SegmentLength says how long it will be. The frame has no frame check
 * sequence (FCS) at the end. The engine checks that the IP header and the
 * segment together fit Choice.EffectiveMtu.
 *
 * @param now               Time of the send, in monotonic nanoseconds.
 * @param frame             The empty frame, in an adapter slot or in a packet
 *        block.
 * @param linkHeaderSizeOut Receives the number of bytes of link header at the
 *        start of the frame (14 for Ethernet II without tags), so the engine
 *        can find the IP packet without knowing the link framing.
 * @return OS_EOK, or an error, which fails the send. The engine gives the frame
 *         up then.
 */
typedef oserr_t (*NetOutputBuild_t)(
    _In_    void*                        context,
    _In_    uint64_t                     now,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame,
    _Out_   uint32_t*                    linkHeaderSizeOut);

/**
 * @brief Begins a frame in a transmit slot of the adapter behind a binding.
 * The core points it at NetBridgeTxBegin, which lists the statuses. OS_EBUSY
 * says that there is no room. Nothing is held on failure. sender is the Sender
 * of the packet.
 */
typedef oserr_t (*NetOutputBeginFrame_t)(
    _In_  void*                  context,
    _In_  const NetBindingRef_t* binding,
    _In_  enum NetPacketClass    packetClass,
    _In_  enum NetFrameSender    sender,
    _Out_ NetFrame_t*            frameOut);

/**
 * @brief Gives up a frame from the BeginFrame function (NetBridgeTxAbort).
 * Nothing is reported for it later.
 */
typedef oserr_t (*NetOutputAbortFrame_t)(
    _In_    void*       context,
    _InOut_ NetFrame_t* frame);

/**
 * @brief The end of a packet, reported once. Status is OS_EOK if the bridge
 * reported that the device finished reading the frame, which does not mean the
 * peer got it. It runs on the worker and must not block.
 * NetOutputPacketCompletion_t says what else it may not do.
 */
typedef void (*NetOutputCompletion_t)(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status);

/**
 * @brief The end of a packet of NetOutputSend. Function runs once, on the
 * worker, with Context, Cookie and the final status.
 *
 * The function must not call NetOutputSend. A send can run the completion of
 * another packet itself, and the bridge only frees the place of a frame after
 * its completion has returned. The function marks work instead, and the work
 * sends later. The host tests check this for the completions that the engine
 * runs itself.
 */
typedef struct NetOutputPacketCompletion {
    NetOutputCompletion_t Function;
    void*                 Context;
    uint64_t              Cookie;
} NetOutputPacketCompletion_t;

/**
 * @brief Hands the written frame of a packet to the adapter (NetBridgeTxCommit).
 * The frame has ended when this returns, whatever the status is. On success the
 * completion runs once, with the transmit result. On failure it never runs.
 */
typedef oserr_t (*NetOutputCommitPacket_t)(
    _In_    void*                              context,
    _InOut_ NetFrame_t*                        frame,
    _In_    const NetOutputPacketCompletion_t* completion);

/**
 * @brief Where the frames of an engine go. All functions are required, and
 * FrameContext is the context of all three. The builder, the neighbor cache and
 * the path MTU function of an address family are set after the engine was
 * created (NetOutputSetBuilder, NetOutputSetNeighbors, NetOutputSetPathMtu).
 */
typedef struct NetOutputConfig {
    NetOutputBeginFrame_t   BeginFrame;
    NetOutputCommitPacket_t CommitPacket;
    NetOutputAbortFrame_t   AbortFrame;
    void*                   FrameContext;
} NetOutputConfig_t;

/**
 * @brief One packet for NetOutputSend.
 */
typedef struct NetOutputPacket {
    // A sender that must keep its local address sets Target.HasSource. ICMP does
    // this for an echo reply, and TCP for the address of its connection.
    NetOutputTarget_t           Target;
    uint8_t                     Protocol;
    NetOutputIpAttributes_t     Ip;
    // Appends the transport segment of SegmentLength bytes. Both are required.
    // The function runs at most once and only inside NetOutputSend, so its
    // context can be a local variable of the sender. It must not call
    // NetOutputSend.
    NetOutputWriteSegment_t     WriteSegment;
    void*                       WriteSegmentContext;
    uint32_t                    SegmentLength;
    // The protocol that the frame is counted for in the bridge. Required.
    enum NetFrameSender         Sender;
    // Completion.Function is required. Completion.Context stays valid until the
    // completion has run.
    NetOutputPacketCompletion_t Completion;
} NetOutputPacket_t;

/**
 * @brief A finished frame that waits for the link address of its next hop. The
 * neighbor cache keeps it and hands it back once, to NetOutputSendWaiting or
 * NetOutputEndWaiting.
 */
typedef struct NetOutputWaitingFrame {
    // The sealed frame. Its destination link address is zero.
    NetPacketRef_t              Packet;
    // The checksum request of the frame, which the packet does not keep.
    NetFrameChecksum_t          Checksum;
    // The adapter binding that the frame was built for.
    NetBindingRef_t             Binding;
    enum NetFrameSender         Sender;
    NetOutputPacketCompletion_t Completion;
} NetOutputWaitingFrame_t;

/**
 * @brief Counters of an engine.
 */
typedef struct NetOutputStats {
    // Frames that were begun and then given up, because the builder or
    // WriteSegment failed or the frame did not pass a check.
    uint64_t FramesAborted;
    // Packets that the bridge took at once, that had to wait for a neighbor,
    // and that were refused with OS_EBUSY or an error.
    uint64_t PacketsSent;
    uint64_t PacketsQueued;
    uint64_t PacketsRefused;
    // Waiting frames that the bridge took when the answer arrived, that made
    // room for a newer frame, and that found no room when the answer arrived.
    uint64_t WaitingSent;
    uint64_t WaitingReplaced;
    uint64_t WaitingNoRoom;
} NetOutputStats_t;

typedef struct NetOutput NetOutput_t;

/**
 * @brief Allocates an engine.
 *
 * @param packets Packet context of the frames that wait for a neighbor. It and
 *                the tables must outlive the engine.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or frame function, or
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
 * @brief Frees an engine. A neighbor cache that sends through it must be
 * destroyed first. NULL is allowed.
 */
__EXTERN void
NetOutputDestroy(
    _In_ NetOutput_t* output);

/**
 * @brief Sets the neighbor cache of one address family, for example that of ARP
 * for NET_FAMILY_IPV4. The module that holds the cache calls this when it is
 * created. Worker thread only. Without a cache a unicast packet of that family
 * is built without a link address.
 *
 * @param neighbors The cache. This engine must be its output engine. It must
 *        stay valid until the engine is quiesced.
 * @return OS_EOK, OS_EINVALPARAMS for an unknown family or a missing cache, or
 *         OS_EEXISTS if the family has a cache.
 */
__EXTERN oserr_t
NetOutputSetNeighbors(
    _In_ NetOutput_t*             output,
    _In_ enum NetAddressFamily    family,
    _In_ struct NetNeighborCache* neighbors);

/**
 * @brief Sets the function that builds the frames of one address family. The IP
 * module of the family calls this when it is created. Worker thread only.
 *
 * @param context Passed to the function on every call. It must stay valid until
 *        the engine is destroyed.
 * @return OS_EOK, OS_EINVALPARAMS for an unknown family or a missing function,
 *         or OS_EEXISTS if the family has a builder.
 */
__EXTERN oserr_t
NetOutputSetBuilder(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family,
    _In_ NetOutputBuild_t      build,
    _In_ void*                 context);

/**
 * @brief Sets the function that knows the path MTU of one address family. The
 * rules and the statuses are those of NetOutputSetBuilder.
 */
__EXTERN oserr_t
NetOutputSetPathMtu(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family,
    _In_ NetOutputPathMtu_t    pathMtu,
    _In_ void*                 context);

/**
 * @brief Resolves a target and chooses its source, path and effective MTU using
 * the same policy as NetOutputSend. No neighbor lookup or packet construction
 * is performed. The result is a snapshot and a later send selects again.
 * It is meant for a transport, which needs EffectiveMtu to size its segments
 * before it sends them. TCP calls it when a connection is made.
 */
__EXTERN oserr_t
NetOutputQueryChoice(
    _In_  NetOutput_t*             output,
    _In_  const NetOutputTarget_t* target,
    _In_  uint64_t                 now,
    _Out_ NetOutputChoice_t*       choiceOut);

/**
 * @brief Sends one packet. The frame goes to the bridge, or it waits on the
 * neighbor entry of its next hop, or the call fails. The engine keeps nothing.
 * The frame is built for the route, the source and the header values of this
 * moment, also when it has to wait.
 *
 * @param packet The packet. It is only read until this returns.
 * @param now    Current time, in monotonic nanoseconds.
 * @return OS_EOK if the bridge has the frame. The completion runs with the
 *         transmit result.
 *         OS_EINPROGRESS if the frame waits for the link address. The completion
 *         runs with the transmit result, or with the reason the frame was
 *         dropped: OS_EHOSTUNREACHABLE if nobody answered or the link was lost,
 *         OS_EBUSY if a newer packet took its place or there was no room when
 *         the answer arrived, OS_ECANCELLED at shutdown, or the error of the
 *         bridge.
 *         OS_EBUSY if the bridge or the adapter has no room, no packet block is
 *         free, or the neighbor cache has no room. The sender may try again.
 *         Any other status is an error. OS_EINVALPARAMS for a bad packet, or
 *         for a target that requires 0.0.0.0 as its source and may not use it.
 *         OS_ENOTCONNECTED if the engine is quiesced or the interface cannot
 *         send. OS_ENOENT if the binding, the zone or the interface is gone, or
 *         for a source that is not assigned. OS_ENETUNREACH without a route, or
 *         for a loopback address as the destination or the source.
 *         OS_EHOSTUNREACHABLE if no route leaves through a usable interface, or
 *         if the neighbor did not answer a short time ago. OS_EPERMISSIONS for a
 *         broadcast that the target does not allow. OS_EMSGSIZE if the packet
 *         does not fit the MTU, as fragmentation is not done here.
 *         OS_ENOTSUPPORTED for an interface without an adapter or an address
 *         family without a builder. Otherwise the error of the builder, of
 *         WriteSegment or of the frame functions.
 *         Nothing is kept after OS_EBUSY or an error, and the completion never
 *         runs.
 */
__EXTERN oserr_t
NetOutputSend(
    _In_ NetOutput_t*             output,
    _In_ const NetOutputPacket_t* packet,
    _In_ uint64_t                 now);

/**
 * @brief Sends a frame that waited for a link address. Only the neighbor cache
 * calls this. The frame leaves as a control frame, so data frames that are under
 * way do not take its place. A frame that finds no room is dropped, counted and
 * ends with OS_EBUSY. Any other failure ends it with that status.
 *
 * @param frame       The waiting frame. Its packet is released here.
 * @param linkAddress Link address of the next hop, NET_MAC_SIZE bytes.
 */
__EXTERN void
NetOutputSendWaiting(
    _In_    NetOutput_t*             output,
    _InOut_ NetOutputWaitingFrame_t* frame,
    _In_    const uint8_t*           linkAddress);

/**
 * @brief Ends a waiting frame without sending it. Its packet is released, and
 * then its completion runs with status. This also works after the engine was
 * quiesced.
 */
__EXTERN void
NetOutputEndWaiting(
    _In_    NetOutput_t*             output,
    _InOut_ NetOutputWaitingFrame_t* frame,
    _In_    oserr_t                  status);

/**
 * @brief Makes every later NetOutputSend fail with OS_ENOTCONNECTED. Frames that
 * wait on a neighbor entry are ended by the neighbor cache, when its module
 * quiesces.
 */
__EXTERN void
NetOutputQuiesce(
    _In_ NetOutput_t* output);

/**
 * @brief Copies out the counters of the engine.
 */
__EXTERN void
NetOutputGetStats(
    _In_  NetOutput_t*      output,
    _Out_ NetOutputStats_t* statsOut);

#endif //!__NETD_OUTPUT_OUTPUT_H__
