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
 * Ethernet II decoding, EtherType dispatch and frame building.
 */

#include "ethernet.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <string.h>

// Where the fields are in an Ethernet II header, in bytes from its start.
#define __ETHERNET_OFFSET_DESTINATION 0
#define __ETHERNET_OFFSET_SOURCE      6
#define __ETHERNET_OFFSET_ETHERTYPE   12

static bool
__IsVlanTag(
    _In_ uint16_t etherType)
{
    return etherType == NET_ETHERTYPE_VLAN ||
           etherType == NET_ETHERTYPE_VLAN_STAG ||
           etherType == NET_ETHERTYPE_VLAN_LEGACY;
}

oserr_t
NetEthernetDecode(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packet,
    _Out_ NetEthernetHeader_t*  headerOut,
    _Out_ enum NetEthernetDrop* reasonOut)
{
    uint8_t  raw[NET_ETHERNET_HEADER_SIZE];
    uint32_t length;
    bool     sealed;
    oserr_t  oserr;

    if (headerOut == NULL || reasonOut == NULL) {
        return OS_EINVALPARAMS;
    }
    *reasonOut = NET_ETHERNET_DROP_NONE;

    // A stale or unsealed packet is misuse, which is told apart from a short
    // frame before the length is looked at.
    oserr = NetPacketIsSealed(context, packet, &sealed);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (!sealed) {
        return OS_EINVALPARAMS;
    }
    oserr = NetPacketGetLength(context, packet, &length);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A frame that is too short is a normal malformed packet, not an error.
    if (length < NET_ETHERNET_HEADER_SIZE) {
        *reasonOut = NET_ETHERNET_DROP_TRUNCATED_ETHERNET;
        return OS_EPROTOCOL;
    }

    // The header may cross a slice boundary, so it is copied out once. The
    // length was checked above, so a copy that fails means the packet layer is
    // at fault.
    oserr = NetPacketCopyTo(context, packet, 0, NET_ETHERNET_HEADER_SIZE, raw, sizeof(raw));
    if (oserr != OS_EOK) {
        ERROR("NET-ETH: reading a checked Ethernet header failed: %u", oserr);
        return oserr;
    }
    memcpy(headerOut->Destination, &raw[__ETHERNET_OFFSET_DESTINATION], NET_MAC_SIZE);
    memcpy(headerOut->Source, &raw[__ETHERNET_OFFSET_SOURCE], NET_MAC_SIZE);
    headerOut->EtherType = DDKReadBe16(&raw[__ETHERNET_OFFSET_ETHERTYPE]);

    // Values below 0x0600 are 802.3 lengths, which need an LLC header that is
    // not supported. A VLAN tag adds four bytes after the addresses and moves
    // every later field. The adapter layer sizes a frame as the MTU plus the
    // 14 bytes of an untagged header, so a full tagged frame has no room
    // there. Tagged frames are refused until that changes.
    if (headerOut->EtherType < NET_ETHERTYPE_MINIMUM || __IsVlanTag(headerOut->EtherType)) {
        *reasonOut = NET_ETHERNET_DROP_UNSUPPORTED_FRAMING;
        return OS_EPROTOCOL;
    }

    headerOut->PayloadOffset = NET_ETHERNET_HEADER_SIZE;
    headerOut->PayloadLength = length - NET_ETHERNET_HEADER_SIZE;
    return OS_EOK;
}

void
NetEthernetDispatcherInit(
    _Out_ NetEthernetDispatcher_t* dispatcher,
    _In_  NetPacketContext_t*      packets)
{
    memset(dispatcher, 0, sizeof(NetEthernetDispatcher_t));
    dispatcher->Packets = packets;
}

oserr_t
NetEthernetRegister(
    _InOut_ NetEthernetDispatcher_t* dispatcher,
    _In_    uint16_t                 etherType,
    _In_    NetEthernetHandler_t     handler,
    _In_    void*                    context)
{
    return NetEthernetRegisterAll(dispatcher, &etherType, 1, handler, context);
}

// Tells if one EtherType of a list can be registered: it is a protocol, it has
// no handler yet, and it is not in the list a second time before position.
static oserr_t
__CheckEtherType(
    _In_ const NetEthernetDispatcher_t* dispatcher,
    _In_ const uint16_t*                etherTypes,
    _In_ uint32_t                       position)
{
    uint16_t etherType = etherTypes[position];
    uint32_t i;

    if (etherType < NET_ETHERTYPE_MINIMUM || __IsVlanTag(etherType)) {
        return OS_EINVALPARAMS;
    }
    for (i = 0; i < dispatcher->HandlerCount; i++) {
        if (dispatcher->Handlers[i].EtherType == etherType) {
            return OS_EEXISTS;
        }
    }
    for (i = 0; i < position; i++) {
        if (etherTypes[i] == etherType) {
            return OS_EEXISTS;
        }
    }
    return OS_EOK;
}

oserr_t
NetEthernetRegisterAll(
    _InOut_ NetEthernetDispatcher_t* dispatcher,
    _In_    const uint16_t*          etherTypes,
    _In_    uint32_t                 count,
    _In_    NetEthernetHandler_t     handler,
    _In_    void*                    context)
{
    oserr_t  oserr;
    uint32_t i;

    if (count == 0) {
        return OS_EOK;
    }
    if (handler == NULL || etherTypes == NULL) {
        return OS_EINVALPARAMS;
    }

    // Everything is checked first, so nothing is registered if one type is
    // refused.
    for (i = 0; i < count; i++) {
        oserr = __CheckEtherType(dispatcher, etherTypes, i);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    if (count > NET_ETHERNET_MAX_HANDLERS - dispatcher->HandlerCount) {
        return OS_EBUSY;
    }

    for (i = 0; i < count; i++) {
        dispatcher->Handlers[dispatcher->HandlerCount].EtherType = etherTypes[i];
        dispatcher->Handlers[dispatcher->HandlerCount].Handler = handler;
        dispatcher->Handlers[dispatcher->HandlerCount].Context = context;
        dispatcher->HandlerCount++;
    }
    return OS_EOK;
}

// Counts a drop and releases the packet. Returns the result of the release,
// so a failed release is visible to the caller even though the drop reason
// is the primary cause.
static oserr_t
__Drop(
    _InOut_ NetEthernetDispatcher_t* dispatcher,
    _InOut_ NetPacketRef_t*          packet,
    _In_    enum NetEthernetDrop     reason)
{
    oserr_t oserr;

    dispatcher->Dropped[reason]++;
    oserr = NetPacketRelease(dispatcher->Packets, packet);
    if (oserr != OS_EOK) {
        dispatcher->ReleaseFailures++;
        ERROR("NET-ETH: releasing a dropped frame (reason %u) failed: %u", reason, oserr);
    }
    return oserr;
}

// Records that the whole frame is the link layer of the packet, so the layers
// above can find the link header again.
static oserr_t
__SetLinkLayer(
    _InOut_ NetEthernetDispatcher_t* dispatcher,
    _In_    const NetPacketRef_t*    packet)
{
    uint32_t length;
    oserr_t  oserr;

    oserr = NetPacketGetLength(dispatcher->Packets, packet, &length);
    if (oserr != OS_EOK) {
        ERROR("NET-ETH: reading the length of a decoded frame failed: %u", oserr);
        return oserr;
    }
    oserr = NetPacketSetLayer(dispatcher->Packets, packet, NET_PACKET_LAYER_LINK, 0, length);
    if (oserr != OS_EOK) {
        ERROR("NET-ETH: recording the link layer range failed: %u", oserr);
        return oserr;
    }
    return OS_EOK;
}

// Hands a frame to the handler of its EtherType. The handler takes the packet
// over. If it returns without consuming the packet, the packet is released
// here to keep the final release of every accepted buffer traceable.
static oserr_t
__Deliver(
    _InOut_ NetEthernetDispatcher_t*         dispatcher,
    _In_    const NetEthernetHandlerEntry_t* entry,
    _In_    uint64_t                         now,
    _InOut_ NetPacketRef_t*                  packet,
    _In_    const NetEthernetHeader_t*       header)
{
    oserr_t oserr;

    dispatcher->Delivered++;
    entry->Handler(entry->Context, now, dispatcher->Packets, packet, header);
    if (!NetPacketRefIsValid(packet)) {
        return OS_EOK;
    }

    dispatcher->HandlerLeaks++;
    WARNING("NET-ETH: handler for EtherType 0x%04x returned without consuming its packet",
            header->EtherType);
    oserr = NetPacketRelease(dispatcher->Packets, packet);
    if (oserr != OS_EOK) {
        ERROR("NET-ETH: releasing a frame its handler left behind failed: %u", oserr);
    }
    return oserr;
}

oserr_t
NetEthernetDispatch(
    _InOut_ NetEthernetDispatcher_t* dispatcher,
    _InOut_ NetPacketRef_t*          packet,
    _In_    uint64_t                 now)
{
    NetEthernetHeader_t  header;
    enum NetEthernetDrop reason;
    uint32_t             i;
    oserr_t              oserr;

    oserr = NetEthernetDecode(dispatcher->Packets, packet, &header, &reason);
    if (oserr != OS_EOK && oserr != OS_EPROTOCOL) {
        // A stale or unsealed packet cannot be dropped, it is not ours to touch.
        return oserr;
    }

    dispatcher->Received++;
    if (oserr == OS_EPROTOCOL) {
        return __Drop(dispatcher, packet, reason);
    }

    // The frame has been validated as far as its link header goes.
    oserr = __SetLinkLayer(dispatcher, packet);
    if (oserr != OS_EOK) {
        return __Drop(dispatcher, packet, NET_ETHERNET_DROP_INVALID_PROTOCOL_LENGTH);
    }

    for (i = 0; i < dispatcher->HandlerCount; i++) {
        if (dispatcher->Handlers[i].EtherType == header.EtherType) {
            return __Deliver(dispatcher, &dispatcher->Handlers[i], now, packet, &header);
        }
    }

    // No module registered a handler for this EtherType. IPv6 frames end up
    // here, for example.
    return __Drop(dispatcher, packet, NET_ETHERNET_DROP_UNSUPPORTED_ETHERTYPE);
}

/**
 * Building frames.
 */

// The buffer of the frame builder holds the Ethernet header and the protocol
// header. A frame without payload also gets its padding from it, so the buffer
// must hold a whole frame of the shortest size.
#define __HEADERS_SIZE (NET_ETHERNET_HEADER_SIZE + NET_ETHERNET_MAX_PROTOCOL_HEADER_SIZE)
_Static_assert(__HEADERS_SIZE >= NET_ETHERNET_MIN_FRAME_SIZE,
               "the header buffer must hold a frame of the shortest size");

// The zero bytes that fill up a frame which has a payload.
static const uint8_t g_padding[NET_ETHERNET_MIN_FRAME_SIZE] = { 0 };

// Writes an Ethernet II header into buffer, which holds NET_ETHERNET_HEADER_SIZE
// bytes. destination and source are link addresses of NET_MAC_SIZE bytes.
static void
__WriteHeader(
    _Out_ uint8_t*       buffer,
    _In_  const uint8_t* destination,
    _In_  const uint8_t* source,
    _In_  uint16_t       etherType)
{
    memcpy(&buffer[__ETHERNET_OFFSET_DESTINATION], destination, NET_MAC_SIZE);
    memcpy(&buffer[__ETHERNET_OFFSET_SOURCE], source, NET_MAC_SIZE);
    DDKWriteBe16(&buffer[__ETHERNET_OFFSET_ETHERTYPE], etherType);
}

// Returns the number of zero bytes that a frame of headerSize header bytes and
// payloadLength payload bytes needs to reach NET_ETHERNET_MIN_FRAME_SIZE.
static uint32_t
__PaddingSize(
    _In_ uint32_t headerSize,
    _In_ uint32_t payloadLength)
{
    if (headerSize >= NET_ETHERNET_MIN_FRAME_SIZE ||
        payloadLength >= NET_ETHERNET_MIN_FRAME_SIZE - headerSize) {
        return 0;
    }
    return NET_ETHERNET_MIN_FRAME_SIZE - headerSize - payloadLength;
}

// Tells if a frame has payload bytes that follow its protocol header.
static bool
__HasPayload(
    _In_ const NetEthernetFrameInput_t* input)
{
    return input->Payload != NULL && input->PayloadLength != 0;
}

// Puts the headers, the payload and the padding into a new packet and seals
// it. headers holds headersSize bytes, which include the padding when the frame
// has no payload. paddingSize is the padding that follows a payload.
static oserr_t
__FillFrame(
    _In_ NetPacketContext_t*            packets,
    _In_ const NetEthernetFrameInput_t* input,
    _In_ const NetPacketRef_t*          packet,
    _In_ const uint8_t*                 headers,
    _In_ uint32_t                       headersSize,
    _In_ uint32_t                       paddingSize)
{
    oserr_t oserr;

    oserr = NetPacketAppendCopy(packets, packet, headers, headersSize);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (__HasPayload(input)) {
        oserr = NetPacketAppendRange(packets, packet, input->Payload, input->PayloadOffset,
                                     input->PayloadLength);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    if (paddingSize != 0) {
        oserr = NetPacketAppendCopy(packets, packet, g_padding, paddingSize);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    oserr = NetPacketSeal(packets, packet);
    if (oserr != OS_EOK) {
        ERROR("NET-ETH: sealing a built frame failed: %u", oserr);
        return oserr;
    }
    return OS_EOK;
}

oserr_t
NetEthernetBuildFrame(
    _In_  NetPacketContext_t*            packets,
    _In_  const NetEthernetFrameInput_t* input,
    _Out_ NetPacketRef_t*                frameOut,
    _Out_ uint32_t*                      linkHeaderSizeOut)
{
    uint8_t        headers[__HEADERS_SIZE] = { 0 };
    NetPacketRef_t packet = NET_PACKET_REF_INVALID;
    uint32_t       headersSize;
    uint32_t       paddingSize;
    oserr_t        oserr;

    *frameOut = NET_PACKET_REF_INVALID;
    if (input->HeaderLength > NET_ETHERNET_MAX_PROTOCOL_HEADER_SIZE) {
        return OS_EINVALPARAMS;
    }

    __WriteHeader(headers, input->Destination, input->Source, input->EtherType);
    if (input->HeaderLength != 0) {
        memcpy(&headers[NET_ETHERNET_HEADER_SIZE], input->Header, input->HeaderLength);
    }
    headersSize = NET_ETHERNET_HEADER_SIZE + input->HeaderLength;
    if (__HasPayload(input)) {
        paddingSize = __PaddingSize(headersSize, input->PayloadLength);
    } else {
        // The padding directly follows the headers. The buffer is zeroed, so
        // the whole frame goes into the packet with one copy.
        headersSize += __PaddingSize(headersSize, 0);
        paddingSize = 0;
    }

    oserr = NetPacketCreateWithClass(packets, input->Class, 0, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __FillFrame(packets, input, &packet, headers, headersSize, paddingSize);
    if (oserr != OS_EOK) {
        NetPacketDiscard(packets, &packet, "NET-ETH", "an Ethernet frame that could not be built");
        return oserr;
    }

    *frameOut = packet;
    *linkHeaderSizeOut = NET_ETHERNET_HEADER_SIZE;
    return OS_EOK;
}
