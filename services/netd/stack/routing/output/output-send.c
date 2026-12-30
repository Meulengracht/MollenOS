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
 * IP output, sending one packet. NetOutputSend runs these steps in order, and
 * each step needs the result of the one before it:
 *   1. Choose the path and the source, and apply the path MTU.
 *   2. Look up the link address of the next hop in the neighbor cache.
 *   3. Begin a frame. If the link address is known, the frame is written into
 *      a transmit slot of the adapter. If it is being asked for, the frame is
 *      written into a packet block, with a zero destination link address.
 *   4. Write the frame: the builder of the address family appends the link and
 *      IP headers, and the WriteSegment function of the packet appends the rest.
 *   5. Commit the frame to the bridge, or leave the block with the neighbor
 *      cache.
 *
 * The neighbor cache hands a waiting frame back once. NetOutputSendWaiting
 * copies it into an adapter slot with the link address filled in, and
 * NetOutputEndWaiting gives it up.
 *
 * The completion of a packet runs once if the call took the packet, and never
 * if it did not. The bridge runs it for every frame that it accepted.
 * __RunCompletion runs it for a waiting frame that never reached the bridge.
 */

#include "output-private.h"
#include "../../base/types/ipdefs.h"
#include <os/syslog.h>
#include <string.h>

// The largest flow label, which is an IPv6 field of 20 bits.
#define __MAX_FLOW_LABEL 0xFFFFFU

// The link address of a broadcast (RFC 894). It never changes, so its neighbor
// has generation zero, which no cache entry has.
static const NetNeighbor_t g_broadcastNeighbor = { .LinkAddress = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF } };

// Checks the parts of a packet that do not depend on the state of the engine.
static bool
__PacketIsValid(
    _In_ const NetOutputPacket_t* packet)
{
    if (packet->Completion.Function == NULL || packet->WriteSegment == NULL || packet->SegmentLength == 0) {
        return false;
    }

    // The bridge only checks the sender of a data frame. A frame that waits
    // leaves as a control frame, so the sender is checked here for both.
    if (packet->Sender == NET_FRAME_SENDER_NONE || (uint32_t)packet->Sender >= NET_FRAME_SENDER_END) {
        return false;
    }

    if (packet->Ip.FlowLabel > __MAX_FLOW_LABEL ||
        (packet->Target.Destination.Family == NET_FAMILY_IPV4 && packet->Ip.FlowLabel != 0)) {
        return false;
    }
    return packet->Ip.Fragmentation >= NET_OUTPUT_FRAGMENT_DEFAULT &&
           packet->Ip.Fragmentation <= NET_OUTPUT_FRAGMENT_ALLOW;
}

// Returns the size of the smallest IP header of an address family. The engine
// sends packets without options, so this is the header that is added.
static uint32_t
__GetIpHeaderSize(
    _In_ enum NetAddressFamily family)
{
    return family == NET_FAMILY_IPV4 ? NET_IPV4_MIN_HEADER_SIZE : NET_IPV6_HEADER_SIZE;
}

// Step 1. Chooses the path and the source of a packet, and checks that a frame
// can leave through the choice and that the segment fits its MTU. The zones of
// the target are already resolved.
static oserr_t
__SelectChoice(
    _In_  NetOutput_t*             output,
    _In_  const NetOutputTarget_t* target,
    _In_  uint32_t                 segmentLength,
    _In_  uint64_t                 now,
    _Out_ NetOutputChoice_t*       choiceOut)
{
    const NetOutputFamilyFunctions_t* functions;
    uint32_t                          headerSize;
    oserr_t                           oserr;

    // Without a builder for the address family no frame can be made, so
    // nothing is chosen either.
    functions = NetOutputGetFamilyFunctions(output, target->Destination.Family);
    if (functions == NULL || functions->Build == NULL) {
        return OS_ENOTSUPPORTED;
    }

    oserr = NetOutputSelectChoiceWithMtu(output, target, now, choiceOut);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (choiceOut->Path.Binding.Generation == 0) {
        // Loopback delivery does not exist yet, and no frame can leave an
        // interface that has no adapter.
        return OS_ENOTSUPPORTED;
    }

    // The comparison is written without a sum, so a very large length cannot
    // wrap around.
    headerSize = __GetIpHeaderSize(target->Destination.Family);
    if (segmentLength > choiceOut->EffectiveMtu || headerSize > choiceOut->EffectiveMtu - segmentLength) {
        return OS_EMSGSIZE;
    }
    return OS_EOK;
}

// Returns the address whose link address a unicast packet needs: the gateway
// of the path, or the destination itself.
static const NetAddress_t*
__GetNextHop(
    _In_ const NetOutputTarget_t* target,
    _In_ const NetOutputChoice_t* choice)
{
    return choice->Path.HasNextHop ? &choice->Path.NextHop : &target->Destination;
}

// Step 2. Fills in the neighbor of the choice from the neighbor cache of the
// address family. A broadcast goes to every host on the link and asks nobody.
// Returns OS_EOK, OS_EINPROGRESS if the link address is being asked for, in
// which case the choice has a neighbor with a zero link address, OS_EBUSY if
// the cache has no room, or OS_EHOSTUNREACHABLE.
static oserr_t
__LookupNeighbor(
    _In_    NetOutput_t*             output,
    _In_    const NetOutputTarget_t* target,
    _In_    uint64_t                 now,
    _InOut_ NetOutputChoice_t*       choice)
{
    const NetOutputFamilyFunctions_t* functions;
    const NetAddress_t*               nextHop;
    oserr_t                           oserr;

    if (choice->Delivery != NET_OUTPUT_DELIVERY_UNICAST) {
        choice->Neighbor = g_broadcastNeighbor;
        choice->HasNeighbor = true;
        return OS_EOK;
    }

    // __SelectChoice checked that the family has functions.
    functions = NetOutputGetFamilyFunctions(output, target->Destination.Family);
    if (functions->Neighbors == NULL) {
        return OS_EOK;
    }

    // Nobody on the link answers for a multicast address.
    nextHop = __GetNextHop(target, choice);
    if (!NetAddressIsUnicast(nextHop)) {
        return OS_EHOSTUNREACHABLE;
    }

    memset(&choice->Neighbor, 0, sizeof(choice->Neighbor));
    oserr = NetNeighborCacheResolve(
        functions->Neighbors,
        now,
        &choice->Path.Interface,
        nextHop,
        &choice->Neighbor
    );
    choice->HasNeighbor = oserr == OS_EOK || oserr == OS_EINPROGRESS;
    return oserr;
}

// Step 4. Writes the link header, the IP header and the transport segment into
// an empty frame, and checks the length of each part. The builder decides how
// long the IP header is, so the MTU is checked again once it is written, before
// any byte of the segment is copied. The caller gives the frame up on failure.
// Returns OS_EOK, the error of the builder or of WriteSegment, OS_EMSGSIZE for
// an IP packet that does not fit the MTU, or OS_EINVALPARAMS for a part whose
// length is not what was said.
static oserr_t
__WriteFrame(
    _In_    NetOutput_t*                 output,
    _In_    const NetOutputPacket_t*     packet,
    _In_    uint64_t                     now,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame)
{
    const NetOutputFamilyFunctions_t* functions;
    uint32_t                          mtu = input->Choice->EffectiveMtu;
    uint32_t                          linkHeaderSize = 0;
    uint32_t                          headersSize;
    uint32_t                          ipHeaderSize;
    uint32_t                          written;
    oserr_t                           oserr;

    // __SelectChoice checked that the family has a builder.
    functions = NetOutputGetFamilyFunctions(output, input->Destination->Family);
    oserr = functions->Build(functions->BuildContext, now, input, frame, &linkHeaderSize);
    if (oserr != OS_EOK) {
        WARNING("NET-OUTPUT: building the headers of a packet of protocol %u failed: %u", packet->Protocol, oserr);
        return oserr;
    }

    headersSize = NetFrameGetLength(frame);
    if (linkHeaderSize > headersSize) {
        WARNING("NET-OUTPUT: the builder reported %u bytes of link header in %u bytes of headers",
                linkHeaderSize, headersSize);
        return OS_EINVALPARAMS;
    }
    ipHeaderSize = headersSize - linkHeaderSize;
    if (ipHeaderSize > mtu || packet->SegmentLength > mtu - ipHeaderSize) {
        return OS_EMSGSIZE;
    }

    oserr = packet->WriteSegment(packet->WriteSegmentContext, now, output->Packets, input, frame);
    if (oserr != OS_EOK) {
        WARNING("NET-OUTPUT: writing a segment of %u bytes of protocol %u failed: %u",
                packet->SegmentLength, packet->Protocol, oserr);
        return oserr;
    }

    // The IP header names the length of the segment, so the two must agree.
    written = NetFrameGetLength(frame) - headersSize;
    if (written != packet->SegmentLength) {
        WARNING("NET-OUTPUT: a segment of protocol %u has %u bytes, and the packet named %u",
                packet->Protocol, written, packet->SegmentLength);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Gives up an open frame in an adapter slot. The caller already has the error
// that it reports, so a failure of the abort is only logged.
static void
__AbortFrame(
    _In_    NetOutput_t* output,
    _InOut_ NetFrame_t*  frame)
{
    oserr_t oserr;

    output->Stats.FramesAborted++;
    oserr = output->Config.AbortFrame(output->Config.FrameContext, frame);
    if (oserr != OS_EOK) {
        ERROR("NET-OUTPUT: aborting the frame of a packet failed: %u", oserr);
    }
}

// Steps 3 to 5 for a known link address. The frame is written straight into an
// adapter slot and committed. Nothing is held on failure.
static oserr_t
__SendNow(
    _In_ NetOutput_t*                 output,
    _In_ const NetOutputPacket_t*     packet,
    _In_ uint64_t                     now,
    _In_ const NetOutputFrameInput_t* input)
{
    const NetOutputConfig_t* config = &output->Config;
    NetFrame_t               frame;
    oserr_t                  oserr;

    // OS_EBUSY is the normal answer of a bridge or an adapter without room, and
    // the sender handles it. No failure of this step leaves a frame behind. Only
    // link frames, such as those of ARP, are control frames.
    oserr = config->BeginFrame(
        config->FrameContext,
        &input->Choice->Path.Binding,
        NET_PACKET_CLASS_DATA,
        packet->Sender,
        &frame
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __WriteFrame(output, packet, now, input, &frame);
    if (oserr != OS_EOK) {
        __AbortFrame(output, &frame);
        return oserr;
    }

    // The frame ends in the commit, whatever the result is.
    oserr = config->CommitPacket(config->FrameContext, &frame, &packet->Completion);
    if (oserr != OS_EOK) {
        // OS_ENOTCONNECTED means that the port or the bridge stopped while the
        // frame was written. In netd that does not happen: everything that stops
        // one of them runs on this thread, before or after a send. A bridge that
        // stopped for a fault has logged it, so nothing is logged here. OS_ENOENT
        // is logged: a port is never removed while a frame is open, so it means
        // that the frame was lost.
        if (oserr != OS_ENOTCONNECTED) {
            WARNING("NET-OUTPUT: the bridge refused a frame for interface slot %u: %u",
                    input->Choice->Path.Interface.Slot, oserr);
        }
        return oserr;
    }
    output->Stats.PacketsSent++;
    return OS_EOK;
}

// Writes the frame of a packet into a new packet block and seals it. On success
// frameOut holds everything that is needed to send the frame later. Returns
// OS_EBUSY if no block is free. Nothing is held on failure.
static oserr_t
__WriteWaitingFrame(
    _In_  NetOutput_t*                 output,
    _In_  const NetOutputPacket_t*     packet,
    _In_  uint64_t                     now,
    _In_  const NetOutputFrameInput_t* input,
    _Out_ NetOutputWaitingFrame_t*     frameOut)
{
    NetFrame_t frame;
    uint32_t   limit;
    oserr_t    oserr;

    // The limit is the length that the frame will have, so a short frame gets a
    // small block. __SelectChoice checked that the IP packet fits the MTU.
    memset(frameOut, 0, sizeof(*frameOut));
    limit = NET_ETHERNET_HEADER_SIZE + __GetIpHeaderSize(input->Destination->Family) + packet->SegmentLength;
    oserr = NetFrameOpenPacket(output->Packets, limit, &frame, &frameOut->Packet);
    if (oserr != OS_EOK) {
        if (oserr != OS_EBUSY) {
            ERROR("NET-OUTPUT: opening a frame of %u bytes in a packet failed: %u", limit, oserr);
        }
        return oserr;
    }

    oserr = __WriteFrame(output, packet, now, input, &frame);
    if (oserr != OS_EOK) {
        output->Stats.FramesAborted++;
        NetPacketDiscard(output->Packets, &frameOut->Packet, "NET-OUTPUT", "a frame that could not be written");
        return oserr;
    }

    oserr = NetFrameSealPacket(output->Packets, &frame, &frameOut->Packet, &frameOut->Checksum);
    if (oserr != OS_EOK) {
        ERROR("NET-OUTPUT: sealing a frame of %u bytes failed: %u", limit, oserr);
        NetPacketDiscard(output->Packets, &frameOut->Packet, "NET-OUTPUT", "a frame that could not be sealed");
        return oserr;
    }

    frameOut->Binding = input->Choice->Path.Binding;
    frameOut->Sender = packet->Sender;
    frameOut->Completion = packet->Completion;
    return OS_EOK;
}

// Steps 3 to 5 for a link address that is being asked for. The frame is written
// into a packet block and left with the neighbor cache.
// Returns OS_EINPROGRESS if the cache has the frame, or the reason it was not
// kept. Nothing is held on failure.
static oserr_t
__SendLater(
    _In_ NetOutput_t*                 output,
    _In_ const NetOutputPacket_t*     packet,
    _In_ const NetOutputTarget_t*     target,
    _In_ uint64_t                     now,
    _In_ const NetOutputFrameInput_t* input)
{
    const NetOutputFamilyFunctions_t* functions;
    NetOutputWaitingFrame_t           waiting;
    NetOutputWaitingFrame_t           replaced;
    oserr_t                           oserr;

    oserr = __WriteWaitingFrame(output, packet, now, input, &waiting);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // __LookupNeighbor found the entry in this cache.
    functions = NetOutputGetFamilyFunctions(output, target->Destination.Family);
    oserr = NetNeighborCacheQueueFrame(
        functions->Neighbors,
        &input->Choice->Path.Interface,
        __GetNextHop(target, input->Choice),
        &waiting,
        &replaced
    );
    if (oserr != OS_EOK) {
        ERROR("NET-OUTPUT: the neighbor cache refused a frame for interface slot %u: %u",
              input->Choice->Path.Interface.Slot, oserr);
        NetPacketDiscard(output->Packets, &waiting.Packet, "NET-OUTPUT", "a frame that could not wait");
        return oserr;
    }
    output->Stats.PacketsQueued++;

    // This runs the completion of another packet, so it is the last step.
    if (NetPacketRefIsValid(&replaced.Packet)) {
        output->Stats.WaitingReplaced++;
        NetOutputEndWaiting(output, &replaced, OS_EBUSY);
    }
    return OS_EINPROGRESS;
}

// Runs the steps of NetOutputSend for a packet that was checked.
static oserr_t
__Send(
    _In_ NetOutput_t*             output,
    _In_ const NetOutputPacket_t* packet,
    _In_ uint64_t                 now)
{
    NetOutputTarget_t     target = packet->Target;
    NetOutputChoice_t     choice;
    NetOutputFrameInput_t input;
    oserr_t               oserr;
    oserr_t               neighborStatus;

    oserr = NetOutputResolveTarget(output->Interfaces, &target);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __SelectChoice(output, &target, packet->SegmentLength, now, &choice);
    if (oserr != OS_EOK) {
        return oserr;
    }
    neighborStatus = __LookupNeighbor(output, &target, now, &choice);
    if (neighborStatus != OS_EOK && neighborStatus != OS_EINPROGRESS) {
        return neighborStatus;
    }

    // The payload is not part of the input. WriteSegment has it in its context.
    input.Choice = &choice;
    input.Destination = &target.Destination;
    input.Protocol = packet->Protocol;
    input.Ip = packet->Ip;
    input.SegmentLength = packet->SegmentLength;
    if (neighborStatus == OS_EINPROGRESS) {
        return __SendLater(output, packet, &target, now, &input);
    }
    return __SendNow(output, packet, now, &input);
}

oserr_t
NetOutputSend(
    _In_ NetOutput_t*             output,
    _In_ const NetOutputPacket_t* packet,
    _In_ uint64_t                 now)
{
    oserr_t oserr;

    if (output == NULL || packet == NULL || !__PacketIsValid(packet)) {
        return OS_EINVALPARAMS;
    }
#ifdef NET_CORE_TEST_HOOKS
    if (output->CompletionState == NET_OUTPUT_COMPLETION_RUNNING) {
        ERROR("NET-OUTPUT: a completion function sent a packet of protocol %u", packet->Protocol);
        return OS_EINVALPARAMS;
    }
#endif
    if (output->State == NET_OUTPUT_ENGINE_QUIESCED) {
        return OS_ENOTCONNECTED;
    }

    oserr = __Send(output, packet, now);
    if (oserr != OS_EOK && oserr != OS_EINPROGRESS) {
        output->Stats.PacketsRefused++;
    }
    return oserr;
}

/**
 * Frames that waited for a neighbor.
 */

// Runs the completion of a packet that never reached the bridge.
static void
__RunCompletion(
    _In_ NetOutput_t*                       output,
    _In_ const NetOutputPacketCompletion_t* completion,
    _In_ oserr_t                            status)
{
#ifdef NET_CORE_TEST_HOOKS
    output->CompletionState = NET_OUTPUT_COMPLETION_RUNNING;
#endif
    completion->Function(completion->Context, completion->Cookie, status);
#ifdef NET_CORE_TEST_HOOKS
    output->CompletionState = NET_OUTPUT_COMPLETION_IDLE;
#endif
}

// Copies a waiting frame into an empty frame in an adapter slot, with the
// checksum request that it was built with. The destination link address is the
// first field of the link header, so the known one goes in front and the copy
// starts after the zero one of the block.
static oserr_t
__CopyWaitingFrame(
    _In_    NetOutput_t*                   output,
    _In_    const NetOutputWaitingFrame_t* waiting,
    _In_    const uint8_t*                 linkAddress,
    _InOut_ NetFrame_t*                    frame)
{
    const NetFrameChecksum_t* checksum = &waiting->Checksum;
    uint32_t                  length;
    oserr_t                   oserr;

    oserr = NetPacketGetLength(output->Packets, &waiting->Packet, &length);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (length < NET_ETHERNET_HEADER_SIZE) {
        return OS_EINVALPARAMS;
    }

    oserr = NetFrameAppend(frame, linkAddress, NET_MAC_SIZE);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = NetFrameAppendPacket(output->Packets, frame, &waiting->Packet, NET_MAC_SIZE, length - NET_MAC_SIZE);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A start of zero means that the frame needs no checksum.
    if (checksum->Start == 0) {
        return OS_EOK;
    }
    return NetFrameSetChecksum(frame, checksum->Start, checksum->Offset, checksum->Udp);
}

// Sends a waiting frame through a control place of the bridge. The packet of
// the frame stays with the caller. Returns OS_EOK if the bridge has the frame
// and will run its completion. Each step logs its own failure, because the same
// status can be normal in one step and a fault in another. A port that stopped,
// lost its link or was removed is normal and is not logged.
static oserr_t
__SendWaitingFrame(
    _In_ NetOutput_t*                   output,
    _In_ const NetOutputWaitingFrame_t* waiting,
    _In_ const uint8_t*                 linkAddress)
{
    const NetOutputConfig_t* config = &output->Config;
    NetFrame_t               frame;
    oserr_t                  oserr;

    oserr = config->BeginFrame(
        config->FrameContext,
        &waiting->Binding,
        NET_PACKET_CLASS_CONTROL,
        waiting->Sender,
        &frame
    );
    if (oserr != OS_EOK) {
        // The port may have been removed or replaced while the frame waited, and
        // then BeginFrame returns OS_ENOENT.
        if (oserr != OS_ENOTCONNECTED && oserr != OS_ENOENT) {
            WARNING("NET-OUTPUT: beginning a frame that waited for a neighbor on interface slot %u failed: %u",
                    waiting->Binding.Interface.Slot, oserr);
        }
        return oserr;
    }

    oserr = __CopyWaitingFrame(output, waiting, linkAddress, &frame);
    if (oserr != OS_EOK) {
        WARNING("NET-OUTPUT: copying a frame that waited for a neighbor on interface slot %u failed: %u",
                waiting->Binding.Interface.Slot, oserr);
        __AbortFrame(output, &frame);
        return oserr;
    }

    oserr = config->CommitPacket(config->FrameContext, &frame, &waiting->Completion);
    if (oserr != OS_EOK) {
        // OS_ENOENT means here that the frame was lost, see __SendNow.
        if (oserr != OS_ENOTCONNECTED) {
            WARNING("NET-OUTPUT: the bridge refused a frame that waited for a neighbor on interface slot %u: %u",
                    waiting->Binding.Interface.Slot, oserr);
        }
        return oserr;
    }
    return OS_EOK;
}

void
NetOutputSendWaiting(
    _In_    NetOutput_t*             output,
    _InOut_ NetOutputWaitingFrame_t* frame,
    _In_    const uint8_t*           linkAddress)
{
    oserr_t oserr;

    // The step that failed logs it, unless the failure is normal. The sender of
    // the packet counts every failure in its completion.
    oserr = __SendWaitingFrame(output, frame, linkAddress);
    if (oserr != OS_EOK) {
        if (oserr == OS_EBUSY) {
            output->Stats.WaitingNoRoom++;
        }
        NetOutputEndWaiting(output, frame, oserr);
        return;
    }

    // The bridge has its own copy and runs the completion.
    output->Stats.WaitingSent++;
    NetPacketDiscard(output->Packets, &frame->Packet, "NET-OUTPUT", "a waiting frame that was sent");
}

void
NetOutputEndWaiting(
    _In_    NetOutput_t*             output,
    _InOut_ NetOutputWaitingFrame_t* frame,
    _In_    oserr_t                  status)
{
    NetPacketDiscard(output->Packets, &frame->Packet, "NET-OUTPUT", "a waiting frame that was not sent");
    __RunCompletion(output, &frame->Completion, status);
}
