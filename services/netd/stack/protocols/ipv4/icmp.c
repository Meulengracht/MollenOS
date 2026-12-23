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
 * ICMP for IPv4: echo replies and destination unreachable. See icmp.h.
 *
 * Both kinds of message take the same path out. The module makes a private
 * packet with the message (__MakeEchoReply, __MakeUnreachable), computes the
 * checksum and seals it (__FinishMessage), and sends it through the output
 * engine (__SendMessage). The completion cookie says which kind it was, so the
 * completion counts it in the right place.
 */

#include "icmp.h"
#include "../../base/packet/checksum.h"
#include "../../base/util/nettime.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

// An ICMP message starts with a type, a code and a checksum, followed by four
// bytes whose meaning depends on the type.
#define __ICMP_HEADER_SIZE     8
#define __ICMP_OFFSET_TYPE     0
#define __ICMP_OFFSET_CODE     1
#define __ICMP_OFFSET_CHECKSUM 2

// The type, the code and the checksum together, which is the part of the
// header that every ICMP message has.
#define __ICMP_COMMON_SIZE 4
// The type and the code together, which say what a message is.
#define __ICMP_KIND_SIZE   2

#define __ICMP_TYPE_ECHO_REPLY         0
#define __ICMP_TYPE_UNREACHABLE        3
#define __ICMP_TYPE_SOURCE_QUENCH      4
#define __ICMP_TYPE_REDIRECT           5
#define __ICMP_TYPE_ECHO_REQUEST       8
#define __ICMP_TYPE_TIME_EXCEEDED      11
#define __ICMP_TYPE_PARAMETER_PROBLEM  12

// The bytes of the datagram payload that an error quotes after the IPv4
// header (RFC 792). They hold the ports of UDP and TCP.
#define __ICMP_QUOTED_PAYLOAD 8

// Fields of the IPv4 header that the error rules read. The low four bits of
// the first byte give the header size in units of four bytes, and the low 13
// bits of the fragment field give the fragment offset.
#define __IPV4_OFFSET_VERSION   0
#define __IPV4_OFFSET_FRAGMENT  6
#define __IPV4_FRAGMENT_OFFSET  0x1FFF

/**
 * @brief The kinds of message the module sends. The completion cookie of a
 * message holds one, so its end is counted for the right kind.
 */
enum __IcmpMessageKind {
    __MESSAGE_ECHO_REPLY = 0,
    __MESSAGE_ERROR
};

struct NetIcmp {
    NetModuleServices_t Services;
    NetIcmpConfig_t     Config;
    // The replies and errors that were sent and whose end has not been
    // reported yet. The module is idle when this is zero. It is
    // counted apart from the statistics, so the shutdown does not depend on
    // them.
    uint32_t            PendingMessages;
    // The token bucket of the errors, kept in nanoseconds of credit. One
    // error costs ErrorInterval, and the credit never grows above
    // ErrorCapacity, which is ErrorBurst errors. ErrorCreditTime is the time
    // the credit was last brought up to date.
    uint64_t            ErrorInterval;
    uint64_t            ErrorCapacity;
    uint64_t            ErrorCredit;
    uint64_t            ErrorCreditTime;
    NetIcmpStats_t      Stats;
};

static void
__Release(
    _In_    NetIcmp_t*      icmp,
    _InOut_ NetPacketRef_t* packet,
    _In_    const char*     what)
{
    NetPacketDiscard(icmp->Services.Packets, packet, "NET-ICMP", what);
}

// Tells if the checksum of a received message is right. It covers the whole
// ICMP message and nothing of the IPv4 header.
static bool
__ChecksumIsValid(
    _In_ NetIcmp_t*             icmp,
    _In_ const NetPacketRef_t*  packet,
    _In_ const NetIpv4Header_t* header)
{
    NetChecksum_t checksum;
    oserr_t       oserr;

    NetChecksumInit(&checksum);
    oserr = NetChecksumAddPacket(icmp->Services.Packets, packet, header->PayloadOffset,
                                 header->PayloadLength, &checksum);
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: summing a checked ICMP message failed: %u", oserr);
        return false;
    }
    return NetChecksumIsValid(&checksum);
}

// Completes a message in a private builder whose checksum field is zero: sums
// the whole message, writes the checksum and seals the packet. The packet is
// released on failure.
static oserr_t
__FinishMessage(
    _In_    NetIcmp_t*      icmp,
    _InOut_ NetPacketRef_t* message,
    _In_    uint32_t        length)
{
    NetPacketContext_t* packets = icmp->Services.Packets;
    NetChecksum_t       checksum;
    uint8_t             field[2];
    oserr_t             oserr;

    NetChecksumInit(&checksum);
    oserr = NetChecksumAddPacket(packets, message, 0, length, &checksum);
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: summing an ICMP message failed: %u", oserr);
        goto release;
    }
    DDKWriteBe16(field, NetChecksumFinish(&checksum));
    oserr = NetPacketWrite(packets, message, __ICMP_OFFSET_CHECKSUM, field, sizeof(field));
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: writing the checksum of an ICMP message failed: %u", oserr);
        goto release;
    }

    oserr = NetPacketSeal(packets, message);
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: sealing an ICMP message failed: %u", oserr);
        goto release;
    }
    return OS_EOK;

release:
    __Release(icmp, message, "an ICMP message that could not be made");
    return oserr;
}

// Makes the echo reply of a request: a private copy of the message with the
// type changed and the checksum computed again.
static oserr_t
__MakeEchoReply(
    _In_  NetIcmp_t*             icmp,
    _In_  const NetPacketRef_t*  request,
    _In_  const NetIpv4Header_t* header,
    _Out_ NetPacketRef_t*        replyOut)
{
    NetPacketContext_t* packets = icmp->Services.Packets;
    NetPacketRef_t      reply = NET_PACKET_REF_INVALID;
    uint8_t             start[__ICMP_COMMON_SIZE] = { __ICMP_TYPE_ECHO_REPLY, 0, 0, 0 };
    oserr_t             oserr;

    *replyOut = NET_PACKET_REF_INVALID;
    oserr = NetPacketCopyRange(packets, request, header->PayloadOffset, header->PayloadLength, 0, &reply);
    if (oserr != OS_EOK) {
        // OS_EBUSY is normal while the packet layer has no room.
        return oserr;
    }

    // The type and code are replaced, and the checksum is zero while the
    // message is summed.
    oserr = NetPacketWrite(packets, &reply, __ICMP_OFFSET_TYPE, start, sizeof(start));
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: writing the type of an echo reply failed: %u", oserr);
        __Release(icmp, &reply, "an echo reply that could not be made");
        return oserr;
    }

    // __FinishMessage releases the reply if it fails, and logs why.
    oserr = __FinishMessage(icmp, &reply, header->PayloadLength);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *replyOut = reply;
    return OS_EOK;
}

// Reports the end of one reply or error. The cookie is the kind of the
// message. It can run inside the send of another message, so it only counts.
// See NetOutputPacketCompletion_t.
static void
__OnMessageCompleted(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    NetIcmp_t* icmp = context;

    icmp->PendingMessages--;
    if (cookie == __MESSAGE_ECHO_REPLY) {
        if (status == OS_EOK) {
            icmp->Stats.RepliesSent++;
        } else {
            icmp->Stats.RepliesFailed++;
        }
        return;
    }

    if (status == OS_EOK) {
        icmp->Stats.ErrorsSent++;
    } else {
        icmp->Stats.ErrorsFailed++;
    }
}

// Appends a finished message to its frame. The context is the packet of the
// message. See NetOutputWriteSegment_t.
static oserr_t
__WriteSegment(
    _In_    void*                        context,
    _In_    uint64_t                     now,
    _In_    NetPacketContext_t*          packets,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame)
{
    const NetPacketRef_t* message = context;

    // The output engine logs a failure.
    return NetFrameAppendPacket(packets, frame, message, 0, input->SegmentLength);
}

// Sends a finished message back to the sender of a received datagram, through
// the interface it arrived on. The source is the address the datagram was
// sent to, when that address is assigned to the interface. The frame gets a copy
// of the message, which is always released here.
static oserr_t
__SendMessage(
    _In_    NetIcmp_t*             icmp,
    _In_    uint64_t               now,
    _In_    const NetIpv4Header_t* header,
    _InOut_ NetPacketRef_t*        message,
    _In_    enum __IcmpMessageKind kind)
{
    NetOutputPacket_t packet;
    uint32_t          length;
    oserr_t           oserr;

    oserr = NetPacketGetLength(icmp->Services.Packets, message, &length);
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: reading the length of an ICMP message failed: %u", oserr);
        __Release(icmp, message, "an ICMP message without a length");
        return oserr;
    }

    memset(&packet, 0, sizeof(packet));
    packet.Target.Destination = header->Source;
    packet.Target.HasSource = NetAddressTableIsAssignedTo(icmp->Services.Addresses, &header->Destination,
                                                         &header->Interface, now);
    packet.Target.Source = header->Destination;
    packet.Target.HasInterface = true;
    packet.Target.Interface = header->Interface;
    packet.Protocol = NET_IP_PROTOCOL_ICMP;
    packet.Ip.HopLimit = icmp->Config.HopLimit;
    packet.WriteSegment = __WriteSegment;
    packet.WriteSegmentContext = message;
    packet.SegmentLength = length;
    packet.Sender = NET_FRAME_SENDER_ICMP;
    packet.Completion.Function = __OnMessageCompleted;
    packet.Completion.Context = icmp;
    packet.Completion.Cookie = kind;

    oserr = NetOutputSend(icmp->Services.Output, &packet, now);
    __Release(icmp, message, "an ICMP message after its send");
    if (oserr != OS_EOK && oserr != OS_EINPROGRESS) {
        // A refusal is normal: there is no room or no route back, or the
        // sender did not answer ARP a moment ago.
        return oserr;
    }

    // __OnMessageCompleted reports the end of this message exactly once, and
    // not before the send has returned. It may have run in the send for an older
    // message, which was counted before.
    icmp->PendingMessages++;
    return OS_EOK;
}

// Answers an echo request. The sender of the request tries again if it wants
// to, so a reply that cannot be sent is only counted.
static void
__ReplyToEcho(
    _In_ NetIcmp_t*             icmp,
    _In_ uint64_t               now,
    _In_ const NetPacketRef_t*  packet,
    _In_ const NetIpv4Header_t* header)
{
    NetPacketRef_t reply;
    oserr_t        oserr;

    oserr = __MakeEchoReply(icmp, packet, header, &reply);
    if (oserr != OS_EOK) {
        icmp->Stats.RepliesRefused++;
        return;
    }

    oserr = __SendMessage(icmp, now, header, &reply, __MESSAGE_ECHO_REPLY);
    if (oserr != OS_EOK) {
        icmp->Stats.RepliesRefused++;
        return;
    }
    icmp->Stats.RepliesAccepted++;
}

// Handles one received ICMP message. See NetIpv4Handler_t. The packet is
// always released.
static void
__Receive(
    _In_    void*                  context,
    _In_    uint64_t               now,
    _In_    NetPacketContext_t*    packets,
    _InOut_ NetPacketRef_t*        packet,
    _In_    const NetIpv4Header_t* header)
{
    NetIcmp_t* icmp = context;
    uint8_t    start[__ICMP_KIND_SIZE];
    oserr_t    oserr;

    icmp->Stats.Received++;
    if (header->PayloadLength < __ICMP_HEADER_SIZE || !__ChecksumIsValid(icmp, packet, header)) {
        icmp->Stats.Malformed++;
        __Release(icmp, packet, "a malformed ICMP message");
        return;
    }

    oserr = NetPacketCopyTo(packets, packet, header->PayloadOffset, sizeof(start), start, sizeof(start));
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: reading the type of a checked ICMP message failed: %u", oserr);
        icmp->Stats.Malformed++;
        __Release(icmp, packet, "an ICMP message that could not be read");
        return;
    }

    if (start[__ICMP_OFFSET_TYPE] == __ICMP_TYPE_ECHO_REQUEST && start[__ICMP_OFFSET_CODE] == 0) {
        icmp->Stats.EchoRequests++;
        // IPv4 hands over broadcasts too. A broadcast echo request gets no
        // reply (RFC 1122 section 3.2.2.6).
        if (header->Delivery == NET_IPV4_DELIVERY_UNICAST) {
            __ReplyToEcho(icmp, now, packet, header);
        } else {
            icmp->Stats.EchoToBroadcast++;
        }
    } else {
        icmp->Stats.Unhandled++;
    }
    __Release(icmp, packet, "a handled ICMP message");
}

/**
 * Destination unreachable.
 */

static bool
__IsErrorType(
    _In_ uint8_t type)
{
    return type == __ICMP_TYPE_UNREACHABLE || type == __ICMP_TYPE_SOURCE_QUENCH ||
           type == __ICMP_TYPE_REDIRECT || type == __ICMP_TYPE_TIME_EXCEEDED ||
           type == __ICMP_TYPE_PARAMETER_PROBLEM;
}

// Reads the type of an ICMP datagram and tells if it is an error message. A
// datagram too short to have a type is treated as one, since nobody can tell
// what it was.
static bool
__IsIcmpError(
    _In_ NetIcmp_t*             icmp,
    _In_ const NetPacketRef_t*  packet,
    _In_ const NetIpv4Header_t* header)
{
    uint8_t type;
    oserr_t oserr;

    if (header->PayloadLength == 0) {
        return true;
    }
    oserr = NetPacketCopyTo(icmp->Services.Packets, packet, header->PayloadOffset, 1, &type, sizeof(type));
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: reading the type of a quoted ICMP message failed: %u", oserr);
        return true;
    }
    return __IsErrorType(type);
}

// Takes one token from the bucket of the errors, if it has one. The credit
// grows with the time since the last call, up to the capacity. Time that
// passes while the bucket is full is not saved up.
static bool
__TakeErrorToken(
    _In_ NetIcmp_t* icmp,
    _In_ uint64_t   now)
{
    uint64_t elapsed;

    if (now > icmp->ErrorCreditTime) {
        elapsed = now - icmp->ErrorCreditTime;
        if (elapsed >= icmp->ErrorCapacity - icmp->ErrorCredit) {
            icmp->ErrorCredit = icmp->ErrorCapacity;
        } else {
            icmp->ErrorCredit += elapsed;
        }
        icmp->ErrorCreditTime = now;
    }

    if (icmp->ErrorCredit < icmp->ErrorInterval) {
        return false;
    }
    icmp->ErrorCredit -= icmp->ErrorInterval;
    return true;
}

// Applies the rules of RFC 1122 section 3.2.2 and the rate limit to a
// datagram. ipHeader holds the first bytes of its IPv4 header. Returns true
// if an error may be sent, and otherwise names the reason.
static bool
__MaySendError(
    _In_  NetIcmp_t*             icmp,
    _In_  uint64_t               now,
    _In_  const NetPacketRef_t*  packet,
    _In_  const NetIpv4Header_t* header,
    _In_  const uint8_t*         ipHeader,
    _Out_ enum NetIcmpSuppress*  reasonOut)
{
    uint16_t fragment = DDKReadBe16(&ipHeader[__IPV4_OFFSET_FRAGMENT]);

    if (header->Protocol == NET_IP_PROTOCOL_ICMP && __IsIcmpError(icmp, packet, header)) {
        *reasonOut = NET_ICMP_SUPPRESS_ICMP_ERROR;
        return false;
    }
    // A directed broadcast looks like the address of a host, so the delivery
    // that IPv4 found is checked as well as the address.
    if (header->Delivery != NET_IPV4_DELIVERY_UNICAST || !NetAddressIsUnicast(&header->Destination)) {
        *reasonOut = NET_ICMP_SUPPRESS_DESTINATION;
        return false;
    }
    if ((fragment & __IPV4_FRAGMENT_OFFSET) != 0) {
        *reasonOut = NET_ICMP_SUPPRESS_FRAGMENT;
        return false;
    }
    if (!NetAddressIsUnicast(&header->Source) || NetAddressIsLoopback(&header->Source)) {
        *reasonOut = NET_ICMP_SUPPRESS_SOURCE;
        return false;
    }

    // The rate limit comes last, so a datagram that may never get an error
    // does not use up a token.
    if (!__TakeErrorToken(icmp, now)) {
        *reasonOut = NET_ICMP_SUPPRESS_RATE;
        return false;
    }
    return true;
}

// Makes a destination unreachable message: the ICMP header, then the quote of
// the datagram, which is its IPv4 header and the first bytes of its payload.
static oserr_t
__MakeUnreachable(
    _In_  NetIcmp_t*             icmp,
    _In_  const NetPacketRef_t*  datagram,
    _In_  const NetIpv4Header_t* header,
    _In_  uint32_t               ipOffset,
    _In_  uint8_t                code,
    _Out_ NetPacketRef_t*        messageOut)
{
    NetPacketContext_t* packets = icmp->Services.Packets;
    NetPacketRef_t      message = NET_PACKET_REF_INVALID;
    uint8_t             start[__ICMP_HEADER_SIZE] = { __ICMP_TYPE_UNREACHABLE, code, 0, 0, 0, 0, 0, 0 };
    uint32_t            quoteLength;
    oserr_t             oserr;

    *messageOut = NET_PACKET_REF_INVALID;
    quoteLength = header->PayloadOffset - ipOffset;
    quoteLength += header->PayloadLength < __ICMP_QUOTED_PAYLOAD ? header->PayloadLength : __ICMP_QUOTED_PAYLOAD;

    // The quote is copied, so the receive buffer of the adapter goes back at
    // once. The headroom takes the ICMP header in front of it.
    oserr = NetPacketCopyRange(packets, datagram, ipOffset, quoteLength, __ICMP_HEADER_SIZE, &message);
    if (oserr != OS_EOK) {
        // OS_EBUSY is normal while the packet layer has no room.
        return oserr;
    }

    oserr = NetPacketPrependCopy(packets, &message, start, sizeof(start));
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: writing the header of a destination unreachable failed: %u", oserr);
        __Release(icmp, &message, "a destination unreachable that could not be made");
        return oserr;
    }

    // __FinishMessage releases the message if it fails, and logs why.
    oserr = __FinishMessage(icmp, &message, __ICMP_HEADER_SIZE + quoteLength);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *messageOut = message;
    return OS_EOK;
}

oserr_t
NetIcmpSendUnreachable(
    _In_ NetIcmp_t*             icmp,
    _In_ uint64_t               now,
    _In_ const NetPacketRef_t*  packet,
    _In_ const NetIpv4Header_t* header,
    _In_ uint8_t                code)
{
    NetPacketMetadata_t metadata;
    NetPacketRef_t      message;
    enum NetIcmpSuppress reason;
    uint8_t             ipHeader[NET_IPV4_MIN_HEADER_SIZE];
    uint32_t            ipOffset;
    oserr_t             oserr;

    if (icmp == NULL || packet == NULL || header == NULL || code > NET_ICMP_UNREACHABLE_MAX_CODE) {
        return OS_EINVALPARAMS;
    }

    // IPv4 recorded where the header of the datagram starts. The quote begins
    // there, and the fragment field is read from it.
    oserr = NetPacketGetMetadata(icmp->Services.Packets, packet, &metadata);
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: reading the metadata of a datagram failed: %u", oserr);
        icmp->Stats.ErrorsRefused++;
        return oserr;
    }
    if (!metadata.Layers[NET_PACKET_LAYER_NETWORK].Valid) {
        ERROR("NET-ICMP: a datagram was handed over without its IPv4 range");
        return OS_EINVALPARAMS;
    }
    ipOffset = metadata.Layers[NET_PACKET_LAYER_NETWORK].Offset;
    oserr = NetPacketCopyTo(icmp->Services.Packets, packet, ipOffset, sizeof(ipHeader), ipHeader,
                            sizeof(ipHeader));
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: reading the IPv4 header of a datagram failed: %u", oserr);
        icmp->Stats.ErrorsRefused++;
        return oserr;
    }

    if (!__MaySendError(icmp, now, packet, header, ipHeader, &reason)) {
        icmp->Stats.ErrorsSuppressed[reason]++;
        return OS_ECANCELLED;
    }

    oserr = __MakeUnreachable(icmp, packet, header, ipOffset, code, &message);
    if (oserr != OS_EOK) {
        icmp->Stats.ErrorsRefused++;
        return oserr;
    }
    oserr = __SendMessage(icmp, now, header, &message, __MESSAGE_ERROR);
    if (oserr != OS_EOK) {
        icmp->Stats.ErrorsRefused++;
        return oserr;
    }
    icmp->Stats.ErrorsAccepted++;
    return OS_EOK;
}

/**
 * The module.
 */

// Tells if the end of every message was reported. Until then
// __OnMessageCompleted can still run with this module. See NetModule_t.IsIdle.
static bool
__IsIdle(
    _In_ void* context)
{
    NetIcmp_t* icmp = context;
    return icmp->PendingMessages == 0;
}

static void
__Destroy(
    _In_ void* context)
{
    free(context);
}

static bool
__ConfigIsValid(
    _In_ const NetIcmpConfig_t* config)
{
    return config->HopLimit != 0 && config->ErrorsPerSecond != 0 &&
           config->ErrorsPerSecond <= NET_NANOSECONDS_PER_SECOND && config->ErrorBurst != 0;
}

oserr_t
NetIcmpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetIpv4_t*                 ipv4,
    _In_  const NetIcmpConfig_t*     config,
    _Out_ NetIcmp_t**                icmpOut)
{
    NetModule_t module;
    NetIcmp_t*  icmp;
    oserr_t     oserr;

    if (services == NULL || ipv4 == NULL || config == NULL || icmpOut == NULL || !__ConfigIsValid(config)) {
        return OS_EINVALPARAMS;
    }

    icmp = calloc(1, sizeof(NetIcmp_t));
    if (icmp == NULL) {
        ERROR("NET-ICMP: failed to allocate the ICMP module");
        return OS_EOOM;
    }
    icmp->Services = *services;
    icmp->Config = *config;

    // The bucket starts full. The capacity fits 64 bits, since the burst has
    // 32 bits and the interval is at most one second.
    icmp->ErrorInterval = NET_NANOSECONDS_PER_SECOND / config->ErrorsPerSecond;
    icmp->ErrorCapacity = icmp->ErrorInterval * config->ErrorBurst;
    icmp->ErrorCredit = icmp->ErrorCapacity;

    // The module receives through IPv4, so it lists no EtherType. The
    // messages that wait for a neighbor are ended by ARP when the stack shuts
    // down, so there is nothing to quiesce here.
    memset(&module, 0, sizeof(module));
    module.Name = "icmp";
    module.Context = icmp;
    module.IsIdle = __IsIdle;
    module.Destroy = __Destroy;
    oserr = services->AddModule(services->CoreContext, &module, NULL);
    if (oserr != OS_EOK) {
        // A refused module was not touched by the stack, so it is freed here.
        ERROR("NET-ICMP: adding the ICMP module to the stack failed: %u", oserr);
        __Destroy(icmp);
        return oserr;
    }

    // From here on the stack frees the module. A failure below is reported,
    // and the module stays with the stack.
    oserr = NetIpv4Register(ipv4, NET_IP_PROTOCOL_ICMP, __Receive, icmp);
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: registering the ICMP handler with IPv4 failed: %u", oserr);
        return oserr;
    }
    *icmpOut = icmp;
    return OS_EOK;
}

void
NetIcmpGetStats(
    _In_  NetIcmp_t*      icmp,
    _Out_ NetIcmpStats_t* statsOut)
{
    *statsOut = icmp->Stats;
}
