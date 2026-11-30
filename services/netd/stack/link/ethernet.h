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
 * Ethernet II header validation and dispatch by EtherType, and the building of
 * the frames that the protocols send.
 *
 * Only untagged Ethernet II frames are understood. A protocol module
 * registers a handler for each EtherType it takes. ARP and IPv4 do that today
 * (see ipv4/arp.h and ipv4/ipv4.h). A frame whose EtherType has no handler,
 * such as IPv6, is counted and dropped.
 */

#ifndef __NETD_LINK_ETHERNET_H__
#define __NETD_LINK_ETHERNET_H__

#include "../types/linkdefs.h"
#include "../packet/packet.h"

// The shortest frame Ethernet carries, counted without the frame check
// sequence. A sender fills a shorter frame up with zero bytes.
#define NET_ETHERNET_MIN_FRAME_SIZE 60

// Values of the type field below this are 802.3 payload lengths, not protocols.
#define NET_ETHERTYPE_MINIMUM 0x0600

#define NET_ETHERTYPE_IPV4 0x0800
#define NET_ETHERTYPE_ARP  0x0806
#define NET_ETHERTYPE_IPV6 0x86DD

// Tag protocol identifiers that start a VLAN tag.
#define NET_ETHERTYPE_VLAN        0x8100
#define NET_ETHERTYPE_VLAN_STAG   0x88A8
#define NET_ETHERTYPE_VLAN_LEGACY 0x9100

#define NET_ETHERNET_MAX_HANDLERS 4

/**
 * @brief Why the Ethernet dispatcher dropped a received frame. Normal malformed
 * traffic is counted by reason and does not log. Internal inconsistencies are
 * reported through error codes and log records instead. The protocols above
 * count their own drops (see NetIpv4Drop in ipv4/ipv4.h).
 */
enum NetEthernetDrop {
    NET_ETHERNET_DROP_NONE = 0,
    NET_ETHERNET_DROP_TRUNCATED_ETHERNET,
    NET_ETHERNET_DROP_UNSUPPORTED_FRAMING,
    NET_ETHERNET_DROP_UNSUPPORTED_ETHERTYPE,
    NET_ETHERNET_DROP_INVALID_PROTOCOL_LENGTH,
    NET_ETHERNET_DROP_COUNT
};

/**
 * @brief A decoded Ethernet header. The addresses are copies. PayloadOffset
 * and PayloadLength give the bytes after the header. They include any
 * trailing padding, which the IP parser removes using its own length.
 */
typedef struct NetEthernetHeader {
    uint8_t  Destination[NET_MAC_SIZE];
    uint8_t  Source[NET_MAC_SIZE];
    uint16_t EtherType;
    uint32_t PayloadOffset;
    uint32_t PayloadLength;
} NetEthernetHeader_t;

/**
 * @brief Checks and decodes the Ethernet header of a sealed packet.
 *
 * @param packet Sealed packet starting with the Ethernet header.
 * @param headerOut Receives the header on success.
 * @param reasonOut Receives the reason when the frame is dropped, and
 *        NET_ETHERNET_DROP_NONE otherwise. Must be writable.
 * @return OS_EOK if the header is valid, OS_EPROTOCOL if the frame is
 *         dropped (see reasonOut), or the error of the packet reference
 *         for misuse such as a stale or unsealed packet.
 */
__EXTERN oserr_t
NetEthernetDecode(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packet,
    _Out_ NetEthernetHeader_t*  headerOut,
    _Out_ enum NetEthernetDrop* reasonOut);

// The largest protocol header that NetEthernetBuildFrame takes. It holds an
// IPv4 header with options (60 bytes) and the fixed IPv6 header (40 bytes).
#define NET_ETHERNET_MAX_PROTOCOL_HEADER_SIZE 64

/**
 * @brief What an Ethernet II frame is built from.
 */
typedef struct NetEthernetFrameInput {
    // The packet class of the new frame (see NetPacketCreateWithClass).
    enum NetPacketClass   Class;
    // The link addresses of the receiver and the sender, NET_MAC_SIZE bytes
    // each.
    const uint8_t*        Destination;
    const uint8_t*        Source;
    // The protocol that follows the Ethernet header.
    uint16_t              EtherType;
    // HeaderLength bytes of the protocol header that directly follows the
    // Ethernet header. For ARP this is the whole message. HeaderLength is at
    // most NET_ETHERNET_MAX_PROTOCOL_HEADER_SIZE.
    const uint8_t*        Header;
    uint32_t              HeaderLength;
    // Optional. When it is set, PayloadLength bytes from PayloadOffset of that
    // sealed packet follow the protocol header. They are referenced, not
    // copied. A frame has no payload when Payload is NULL or PayloadLength is
    // zero. PayloadOffset and PayloadLength are not read when Payload is NULL.
    const NetPacketRef_t* Payload;
    uint32_t              PayloadOffset;
    uint32_t              PayloadLength;
} NetEthernetFrameInput_t;

/**
 * @brief Builds a sealed Ethernet II frame: the Ethernet header, the protocol
 * header and the payload, in that order. A frame that is shorter than
 * NET_ETHERNET_MIN_FRAME_SIZE is filled up with zero bytes after the payload.
 * The receiver ignores them, since its protocol knows its own length.
 *
 * Nothing is left behind on failure. A packet that was already created is
 * released here, so the caller never holds a half-built frame.
 *
 * @param input             What the frame is built from.
 * @param frameOut          Receives the new frame, or an invalid reference on
 *                          failure.
 * @param linkHeaderSizeOut Receives the number of bytes of link header at the
 *                          start of the frame (NET_ETHERNET_HEADER_SIZE).
 *                          Only written on success.
 * @return OS_EOK, OS_EINVALPARAMS for a protocol header that is too long, or
 *         the error of the packet layer: OS_EBUSY if it has no room, OS_EBUFFER
 *         if the frame is larger than a packet may be.
 */
__EXTERN oserr_t
NetEthernetBuildFrame(
    _In_  NetPacketContext_t*            packets,
    _In_  const NetEthernetFrameInput_t* input,
    _Out_ NetPacketRef_t*                frameOut,
    _Out_ uint32_t*                      linkHeaderSizeOut);

/**
 * @brief Called for a frame whose EtherType has a registered handler. The
 * handler takes over the packet and must release it or move the reference to
 * the next stage, which clears the reference. A reference that is still valid
 * when the handler returns is released by the dispatcher and counted.
 *
 * @param now Time at which the frame is handled, in monotonic nanoseconds.
 */
typedef void (*NetEthernetHandler_t)(
    _In_    void*                      context,
    _In_    uint64_t                   now,
    _In_    NetPacketContext_t*        packets,
    _InOut_ NetPacketRef_t*            packet,
    _In_    const NetEthernetHeader_t* header);

// One entry of the EtherType handler table: the handler of one EtherType and
// the context it is called with.
typedef struct NetEthernetHandlerEntry {
    uint16_t             EtherType;
    NetEthernetHandler_t Handler;
    void*                Context;
} NetEthernetHandlerEntry_t;

/**
 * @brief One dispatcher: the handlers of the EtherTypes and the counters of
 * what happened to the frames.
 */
typedef struct NetEthernetDispatcher {
    // The packet context of the frames it is given.
    NetPacketContext_t*       Packets;
    // HandlerCount entries, one for each EtherType that has a handler.
    NetEthernetHandlerEntry_t Handlers[NET_ETHERNET_MAX_HANDLERS];
    uint32_t                  HandlerCount;

    // Every received frame is either delivered or dropped for exactly one
    // reason, so Received equals Delivered plus the sum of Dropped.
    uint64_t                  Received;
    uint64_t                  Delivered;
    uint64_t                  Dropped[NET_ETHERNET_DROP_COUNT];
    // Packets a handler returned without consuming them.
    uint64_t                  HandlerLeaks;
    // Releases of dropped packets that failed. The release error is returned
    // to the caller and the packet stays in place.
    uint64_t                  ReleaseFailures;
} NetEthernetDispatcher_t;

/**
 * @brief Sets up a dispatcher without handlers and with all counters at zero.
 *
 * @param packets The packet context of the frames it will be given. Must
 *                outlive the dispatcher.
 */
__EXTERN void
NetEthernetDispatcherInit(
    _Out_ NetEthernetDispatcher_t* dispatcher,
    _In_  NetPacketContext_t*      packets);

/**
 * @brief Registers the handler for an EtherType.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a type that is not a protocol (a length
 *         field or a VLAN tag), OS_EEXISTS if the type has a handler, or
 *         OS_EBUSY if the table is full.
 */
__EXTERN oserr_t
NetEthernetRegister(
    _InOut_ NetEthernetDispatcher_t* dispatcher,
    _In_    uint16_t                 etherType,
    _In_    NetEthernetHandler_t     handler,
    _In_    void*                    context);

/**
 * @brief Registers one handler for several EtherTypes. Every type is checked
 * before the first one is registered, so a refusal changes nothing.
 *
 * @param etherTypes List of count types. A type must not be in it twice.
 * @return OS_EOK, also for an empty list. Otherwise the errors of
 *         NetEthernetRegister. OS_EEXISTS also covers a type that is in the
 *         list twice.
 */
__EXTERN oserr_t
NetEthernetRegisterAll(
    _InOut_ NetEthernetDispatcher_t* dispatcher,
    _In_    const uint16_t*          etherTypes,
    _In_    uint32_t                 count,
    _In_    NetEthernetHandler_t     handler,
    _In_    void*                    context);

/**
 * @brief Decodes a received frame and hands it to the matching handler. A
 * frame that was read is always consumed. If it is dropped, it is counted by
 * reason and released here.
 *
 * A packet that cannot be read at all is not touched: a stale or unsealed
 * reference, or a failure of the packet layer. It stays with the caller, which
 * gets the error and gives up the packet if it holds one.
 *
 * @param packet Sealed frame. The reference is cleared on return, unless the
 *        packet could not be read or could not be released.
 * @param now Time at which the frame is handled. It is passed to the handler.
 * @return OS_EOK, the error of reading the packet, or the error of releasing
 *         a dropped packet. The drop is counted even then, so the release
 *         error is never hidden by it.
 */
__EXTERN oserr_t
NetEthernetDispatch(
    _InOut_ NetEthernetDispatcher_t* dispatcher,
    _InOut_ NetPacketRef_t*          packet,
    _In_    uint64_t                 now);

#endif //!__NETD_LINK_ETHERNET_H__
