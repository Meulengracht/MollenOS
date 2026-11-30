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
 * IP output, one attempt to send a request. An attempt runs these steps in
 * order, and each step needs the result of the one before it:
 *   1. Choose the path and the source, and apply the path MTU.
 *   2. Resolve the link address of the next hop.
 *   3. Let the Finalize function of the request make the transport segment.
 *   4. Let the builder of the address family make the frame.
 *   5. Hand the frame to the bridge with the Transmit function.
 * The payload of the request is only read. Packets that a step makes are
 * released here unless the bridge took them.
 *
 * Every step reports with a status. Step 2 and step 5 can also find that the
 * request has to wait. The attempt then parks the request itself and counts
 * as a success, because the request lives on. The same holds when step 5
 * finds that the binding of the choice is gone and the request chooses again.
 */

#include "output-private.h"
#include "../types/ipdefs.h"
#include <ddk/utils.h>

static bool
__SamePacket(
    _In_ const NetPacketRef_t* a,
    _In_ const NetPacketRef_t* b)
{
    return a->Context == b->Context && a->Slot == b->Slot && a->Generation == b->Generation;
}


// Releases a packet that a step of the attempt made, if there is one. what
// names the packet in the log if the release fails.
static void
__ReleaseTemporary(
    _In_    NetOutput_t*    output,
    _InOut_ NetPacketRef_t* packet,
    _In_    const char*     what)
{
    if (!NetPacketRefIsValid(packet)) {
        return;
    }
    NetPacketDiscard(output->Packets, packet, "NET-OUTPUT", what);
}

// Tells if a packet that Finalize or the builder returned is one of the
// packets it was given: the payload of the request, or the payload of the
// frame input, which is the segment once Finalize has made one. Both functions
// must return a packet of their own.
static bool
__IsInputPacket(
    _In_ const NetOutputRecord_t*     record,
    _In_ const NetOutputFrameInput_t* input,
    _In_ const NetPacketRef_t*        packet)
{
    return __SamePacket(packet, &record->Payload) || __SamePacket(packet, &input->Payload);
}

// Checks a packet that Finalize or the builder returned. It must be a packet
// of its own, and a sealed packet of the request's class. Checking the class
// at this boundary keeps a control request from using a data frame in the
// bridge. madeBy names the function in the log.
// Returns OS_EOK with the length of the packet, OS_EINVALPARAMS for a packet
// the function was given, one that is not sealed or one of another class, or
// the error of the packet layer for a reference that names no packet.
static oserr_t
__CheckReturnedPacket(
    _In_  NetOutput_t*                 output,
    _In_  uint32_t                     slot,
    _In_  const NetOutputFrameInput_t* input,
    _In_  const NetPacketRef_t*        packet,
    _In_  const char*                  madeBy,
    _Out_ uint32_t*                    lengthOut)
{
    const NetOutputRecord_t* record = &output->Records[slot];
    enum NetPacketClass      packetClass;
    oserr_t                  oserr;

    if (__IsInputPacket(record, input, packet)) {
        WARNING("NET-OUTPUT: %s of request slot %u returned a packet it was given", madeBy, slot);
        return OS_EINVALPARAMS;
    }

    oserr = NetOutputInspectPacket(output, packet, &packetClass, lengthOut);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (packetClass != record->Class) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Releases what Finalize or the builder returned when the attempt cannot use
// it. A packet that the function was given is only forgotten and never
// released, because it belongs to the request or to the attempt. That keeps
// the payload alive even when a function breaks the rule and returns it.
static void
__ReleaseRefused(
    _In_    NetOutput_t*                 output,
    _In_    const NetOutputRecord_t*     record,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetPacketRef_t*              packet,
    _In_    const char*                  what)
{
    if (__IsInputPacket(record, input, packet)) {
        *packet = NET_PACKET_REF_INVALID;
        return;
    }
    __ReleaseTemporary(output, packet, what);
}

// Tells if a transport segment of the given length fits the MTU of the choice
// once the IP header is added. The comparison is written without a sum, so a
// very large length cannot wrap around.
static bool
__FitsMtu(
    _In_ const NetOutputRecord_t* record,
    _In_ uint32_t                 length)
{
    uint32_t mtu = record->Choice.EffectiveMtu;
    uint32_t headerSize;

    // The engine sends IPv4 packets without options, so the smallest header
    // is the one that is added.
    headerSize = record->Request.Target.Destination.Family == NET_FAMILY_IPV4 ?
                 NET_IPV4_MIN_HEADER_SIZE : NET_IPV6_HEADER_SIZE;
    return length <= mtu && headerSize <= mtu - length;
}

// Step 1. Chooses the path and the source for a request, and checks that a
// frame can leave through the choice and that the payload fits its MTU.
static oserr_t
__SelectRequestChoice(
    _In_ NetOutput_t*       output,
    _In_ NetOutputRecord_t* record,
    _In_ uint64_t           now)
{
    const NetOutputFamilyFunctions_t* functions;
    oserr_t                           oserr;

    // Without a builder for the address family no frame can be made, so
    // nothing is chosen either.
    functions = NetOutputGetFamilyFunctions(output, record->Request.Target.Destination.Family);
    if (functions == NULL || functions->Build == NULL) {
        return OS_ENOTSUPPORTED;
    }

    oserr = NetOutputSelectChoiceWithMtu(output, &record->Request.Target, now, &record->Choice);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (record->Choice.Path.Binding.Generation == 0) {
        // Loopback delivery does not exist yet, and no frame can leave an
        // interface that has no adapter.
        return OS_ENOTSUPPORTED;
    }
    if (!__FitsMtu(record, record->PayloadLength)) {
        return OS_EBUFFER;
    }
    return OS_EOK;
}

// Step 2. Asks the resolver of the address family for the link address of the
// next hop, which is the gateway of the path or the destination itself.
// Without a resolver the frame is built without a link address.
// Returns OS_EOK, OS_EINPROGRESS if the request has to wait for the neighbor,
// OS_EBUSY if the resolver has no room to resolve now, or OS_EHOSTUNREACHABLE
// for every other error of the resolver.
static oserr_t
__ResolveNeighbor(
    _In_ NetOutput_t*       output,
    _In_ NetOutputRecord_t* record,
    _In_ uint64_t           now)
{
    const NetOutputFamilyFunctions_t* functions;
    NetOutputChoice_t*                choice = &record->Choice;
    const NetAddress_t*               nextHop;
    oserr_t                           oserr;

    // __SelectRequestChoice checked that the family has functions.
    functions = NetOutputGetFamilyFunctions(output, record->Request.Target.Destination.Family);
    if (functions->Resolve == NULL) {
        return OS_EOK;
    }

    nextHop = choice->Path.HasNextHop ? &choice->Path.NextHop : &record->Request.Target.Destination;
    oserr = functions->Resolve(functions->ResolveContext, now, &choice->Path.Interface, nextHop,
                               &choice->Neighbor);
    if (oserr == OS_EINPROGRESS || oserr == OS_EBUSY) {
        // OS_EBUSY says that the neighbor module has no room to resolve now.
        // The neighbor may well be there, so the request ends with that status
        // and its sender can tell it from a host that did not answer.
        return oserr;
    }
    if (oserr != OS_EOK) {
        return OS_EHOSTUNREACHABLE;
    }
    choice->HasNeighbor = true;
    return OS_EOK;
}

// Step 3. Runs the Finalize function of the request and checks the segment it
// made: a new sealed packet of the request's class that fits the MTU. A
// segment that fails a check is released here.
// Returns OS_EOK, the error of Finalize, OS_EINVALPARAMS for a segment that
// is the payload itself, is not sealed or has another class, the error of the
// packet layer for a segment that names no packet, or OS_EBUFFER for one that
// does not fit the MTU.
static oserr_t
__FinalizeSegment(
    _In_  NetOutput_t*                 output,
    _In_  uint32_t                     slot,
    _In_  uint64_t                     now,
    _In_  const NetOutputFrameInput_t* input,
    _Out_ NetPacketRef_t*              segmentOut)
{
    NetOutputRecord_t* record = &output->Records[slot];
    NetPacketRef_t     segment = NET_PACKET_REF_INVALID;
    uint32_t           segmentLength;
    oserr_t            oserr;

    *segmentOut = NET_PACKET_REF_INVALID;

    oserr = record->Request.Finalize(record->Request.FinalizeContext, now, output->Packets, input,
                                     &segment);
    if (oserr != OS_EOK) {
        // Finalize should leave no segment behind when it fails. One that it
        // left anyway is released below.
        goto release;
    }

    oserr = __CheckReturnedPacket(output, slot, input, &segment, "finalize", &segmentLength);
    if (oserr != OS_EOK) {
        goto release;
    }
    if (!__FitsMtu(record, segmentLength)) {
        oserr = OS_EBUFFER;
        goto release;
    }
    *segmentOut = segment;
    return OS_EOK;

release:
    __ReleaseRefused(output, record, input, &segment, "a refused transport segment");
    return oserr;
}

// Step 4. Runs the builder and checks the frame it made: a new sealed
// packet of the request's class, with an IP packet that fits the MTU. A frame
// that fails a check is released here.
// Returns OS_EOK, the error of the builder, OS_EINVALPARAMS for a frame that
// is one of the packets the builder was given, is not sealed, has another
// class or is shorter than its link header, the error of the packet layer for
// a frame that names no packet, or OS_EBUFFER for an IP packet that does not
// fit the MTU.
static oserr_t
__BuildFrame(
    _In_  NetOutput_t*                 output,
    _In_  uint32_t                     slot,
    _In_  uint64_t                     now,
    _In_  const NetOutputFrameInput_t* input,
    _Out_ NetPacketRef_t*              frameOut)
{
    const NetOutputFamilyFunctions_t* functions;
    NetOutputRecord_t*                record = &output->Records[slot];
    NetPacketRef_t                    frame = NET_PACKET_REF_INVALID;
    uint32_t                          linkHeaderSize = 0;
    uint32_t                          frameLength;
    oserr_t                           oserr;

    *frameOut = NET_PACKET_REF_INVALID;

    // __SelectRequestChoice checked that the family has a builder.
    functions = NetOutputGetFamilyFunctions(output, record->Request.Target.Destination.Family);
    oserr = functions->Build(functions->BuildContext, now, output->Packets, input, &frame, &linkHeaderSize);
    if (oserr != OS_EOK) {
        // The builder should leave no frame behind when it fails. One that it
        // left anyway is released below.
        goto release;
    }

    // input->Payload is the payload of the request, or the segment that
    // Finalize made from it. The frame must be neither of them.
    oserr = __CheckReturnedPacket(output, slot, input, &frame, "build", &frameLength);
    if (oserr != OS_EOK) {
        goto release;
    }

    // Options and extension headers are only known after Build. Apply the
    // path MTU to the finished IP packet, which is the frame without the
    // link header that Build reported.
    if (frameLength < linkHeaderSize) {
        oserr = OS_EINVALPARAMS;
        goto release;
    }
    if (frameLength - linkHeaderSize > record->Choice.EffectiveMtu) {
        oserr = OS_EBUFFER;
        goto release;
    }
    *frameOut = frame;
    return OS_EOK;

release:
    __ReleaseRefused(output, record, input, &frame, "a refused frame");
    return oserr;
}

// Step 5. Hands the frame to the bridge, bound to the binding of the choice.
// A frame that the bridge does not take is released here.
// Returns OS_EOK if the request lives on: the bridge took the frame and the
// request is COMMITTED, the bridge had no room and the request is parked for
// it, or the binding was gone and the request chooses again. Any other status
// is the reason the frame cannot be sent.
static oserr_t
__TransmitFrame(
    _In_    NetOutput_t*    output,
    _In_    uint32_t        slot,
    _In_    uint64_t        now,
    _InOut_ NetPacketRef_t* frame)
{
    NetOutputRecord_t* record = &output->Records[slot];
    oserr_t            oserr;

    oserr = output->Config.Transmit(
        output->Config.TransmitContext,
        frame,
        &record->Choice.Path.Binding,
        record->Class,
        NetOutputMakeTxCookie(record, slot)
    );
    if (oserr == OS_EOK) {
        output->Stats.Committed++;
        record->State = NET_OUTPUT_RECORD_COMMITTED;
        return OS_EOK;
    }

    // The bridge did not take the frame, so it is still ours.
    __ReleaseTemporary(output, frame, "an unsent frame");
    if (oserr == OS_EBUSY) {
        NetOutputPark(output, record, NET_OUTPUT_RECORD_WAIT_CAPACITY, now);
        return OS_EOK;
    }

    // The binding was detached, replaced or cannot send, and the tables may
    // not show it yet. The frame never left, so another choice can be tried.
    if (NetOutputChooseAgainAfterRefusal(output, slot, oserr, now)) {
        return OS_EOK;
    }
    return oserr;
}

oserr_t
NetOutputAttempt(
    _In_ NetOutput_t* output,
    _In_ uint32_t     slot,
    _In_ uint64_t     now)
{
    NetOutputRecord_t*    record = &output->Records[slot];
    NetOutputFrameInput_t input;
    NetPacketRef_t        segment = NET_PACKET_REF_INVALID;
    NetPacketRef_t        frame = NET_PACKET_REF_INVALID;
    oserr_t               oserr;

    oserr = __SelectRequestChoice(output, record, now);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A neighbor that is being resolved parks the request. It tries again
    // when the neighbor module reports a change.
    oserr = __ResolveNeighbor(output, record, now);
    if (oserr == OS_EINPROGRESS) {
        NetOutputPark(output, record, NET_OUTPUT_RECORD_WAIT_NEIGHBOR, now);
        return OS_EOK;
    }
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The choice is complete. This is what Finalize and Build get to see.
    input.Choice = &record->Choice;
    input.Destination = &record->Request.Target.Destination;
    input.Protocol = record->Request.Protocol;
    input.Class = record->Class;
    input.Ip = record->Request.Ip;
    input.Payload = record->Payload;

    // Without a Finalize function the payload already is the segment.
    if (record->Request.Finalize != NULL) {
        oserr = __FinalizeSegment(output, slot, now, &input, &segment);
        if (oserr != OS_EOK) {
            return oserr;
        }
        input.Payload = segment;
    }

    // The segment is only an input of Build. It is released as soon as Build
    // returns, whatever the result, and made again for the next attempt.
    oserr = __BuildFrame(output, slot, now, &input, &frame);
    __ReleaseTemporary(output, &segment, "a transport segment");
    if (oserr != OS_EOK) {
        return oserr;
    }
    return __TransmitFrame(output, slot, now, &frame);
}
