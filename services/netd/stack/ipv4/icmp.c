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
 * ICMP echo for IPv4. See icmp.h.
 */

#include "icmp.h"
#include "../packet/checksum.h"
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

#define __ICMP_TYPE_ECHO_REPLY   0
#define __ICMP_TYPE_ECHO_REQUEST 8

struct NetIcmp {
    NetModuleServices_t Services;
    NetIcmpConfig_t     Config;
    // The replies that the output engine took and has not reported the end
    // of yet. The module is idle when this is zero. It is counted apart from
    // the statistics, so the shutdown does not depend on them.
    uint32_t            PendingReplies;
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
    NetChecksum_t       checksum;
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
        goto release;
    }
    NetChecksumInit(&checksum);
    oserr = NetChecksumAddPacket(packets, &reply, 0, header->PayloadLength, &checksum);
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: summing an echo reply failed: %u", oserr);
        goto release;
    }
    DDKWriteBe16(&start[__ICMP_OFFSET_CHECKSUM], NetChecksumFinish(&checksum));
    oserr = NetPacketWrite(packets, &reply, __ICMP_OFFSET_TYPE, start, sizeof(start));
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: writing the checksum of an echo reply failed: %u", oserr);
        goto release;
    }

    oserr = NetPacketSeal(packets, &reply);
    if (oserr != OS_EOK) {
        ERROR("NET-ICMP: sealing an echo reply failed: %u", oserr);
        goto release;
    }
    *replyOut = reply;
    return OS_EOK;

release:
    __Release(icmp, &reply, "an echo reply that could not be made");
    return oserr;
}

// Reports the end of one echo reply. See NetOutputCompletion_t.
static void
__OnReplyCompleted(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    NetIcmp_t* icmp = context;

    icmp->PendingReplies--;
    if (status == OS_EOK) {
        icmp->Stats.RepliesSent++;
    } else {
        icmp->Stats.RepliesFailed++;
    }
}

// Answers an echo request. The reply goes back to the sender, from the address
// the request was sent to and through the interface it arrived on.
static void
__ReplyToEcho(
    _In_ NetIcmp_t*             icmp,
    _In_ uint64_t               now,
    _In_ const NetPacketRef_t*  packet,
    _In_ const NetIpv4Header_t* header)
{
    NetOutputRequest_t request;
    NetOutputRef_t     requestRef;
    NetPacketRef_t     reply;
    oserr_t            oserr;

    oserr = __MakeEchoReply(icmp, packet, header, &reply);
    if (oserr != OS_EOK) {
        icmp->Stats.RepliesRefused++;
        return;
    }

    memset(&request, 0, sizeof(request));
    request.Target.Destination = header->Source;
    request.Target.HasSource = true;
    request.Target.Source = header->Destination;
    request.Target.HasInterface = true;
    request.Target.Interface = header->Interface;
    request.Protocol = NET_IP_PROTOCOL_ICMP;
    request.Ip.HopLimit = icmp->Config.HopLimit;
    request.Account = icmp->Config.Account;
    request.Completion = __OnReplyCompleted;
    request.CompletionContext = icmp;

    oserr = NetOutputSubmit(icmp->Services.Output, &request, &reply, now, &requestRef);
    if (oserr != OS_EOK) {
        // A refusal is normal: the account limit is reached, there is no
        // route back, or the sender did not answer ARP a moment ago. The
        // sender of the request tries again if it wants to.
        icmp->Stats.RepliesRefused++;
        __Release(icmp, &reply, "an echo reply that was not accepted");
        return;
    }

    // The engine reports the end of an accepted reply exactly once with
    // __OnReplyCompleted, and never from inside NetOutputSubmit.
    icmp->PendingReplies++;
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
        __ReplyToEcho(icmp, now, packet, header);
    } else {
        icmp->Stats.Unhandled++;
    }
    __Release(icmp, packet, "a handled ICMP message");
}

// Tells if the output engine has reported the end of every reply. Until then
// it still calls __OnReplyCompleted with this module. See NetModule_t.IsIdle.
static bool
__IsIdle(
    _In_ void* context)
{
    NetIcmp_t* icmp = context;
    return icmp->PendingReplies == 0;
}

static void
__Destroy(
    _In_ void* context)
{
    free(context);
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

    if (services == NULL || ipv4 == NULL || config == NULL || icmpOut == NULL || config->HopLimit == 0) {
        return OS_EINVALPARAMS;
    }

    icmp = calloc(1, sizeof(NetIcmp_t));
    if (icmp == NULL) {
        ERROR("NET-ICMP: failed to allocate the ICMP module");
        return OS_EOOM;
    }
    icmp->Services = *services;
    icmp->Config = *config;

    // The module receives through IPv4, so it lists no EtherType. The replies
    // that wait are ended by the output engine when the stack shuts down, so
    // there is nothing to quiesce here.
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
