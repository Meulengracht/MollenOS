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
 *   3. Begin a frame, which takes a transmit slot of the adapter.
 *   4. Let the builder of the address family append the link and IP headers.
 *   5. Append the transport segment: with the WriteSegment function of the
 *      request, or the payload as it is.
 *   6. Commit the frame.
 * The frame is written straight into the adapter slot (packet/frame.h). The
 * payload of the request is only read, so every attempt writes the same
 * bytes again.
 *
 * Every step reports with a status. Three steps can also find that the
 * request lives on without a frame: step 2 parks it for a neighbor, step 3
 * parks it when the bridge has no room, and steps 3 and 6 let it choose again
 * when the binding of the choice is gone. The attempt then counts as a
 * success.
 *
 * From step 3 on the attempt holds an open frame. Every way out of the
 * attempt commits that frame or aborts it, so no adapter slot stays behind.
 */

#include "output-private.h"
#include "../../base/types/ipdefs.h"
#include <ddk/utils.h>

// The limited broadcast address, which the resolver of IPv4 maps to the
// broadcast link address.
static const NetAddress_t g_everyHost = { .Family = NET_FAMILY_IPV4, .Bytes = { 255, 255, 255, 255 } };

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
// frame can leave through the choice and that the segment fits its MTU.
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
    if (!__FitsMtu(record, record->SegmentLength)) {
        return OS_EMSGSIZE;
    }
    return OS_EOK;
}

// Step 2. Asks the resolver of the address family for the link address of the
// next hop, which is the gateway of the path, the destination itself, or
// every host on the link for a broadcast.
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

    // A broadcast reaches every host on the link, which the resolver gives
    // the link address of when it is asked for 255.255.255.255. A directed
    // broadcast must not make it ask the link who has that address.
    if (choice->Delivery != NET_OUTPUT_DELIVERY_UNICAST) {
        nextHop = &g_everyHost;
    } else if (choice->Path.HasNextHop) {
        nextHop = &choice->Path.NextHop;
    } else {
        nextHop = &record->Request.Target.Destination;
    }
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

// Step 3. Begins the frame of an attempt on the binding of the choice.
// Returns OS_EOK with the open frame. Otherwise frameOut is closed, and
// requestLivesOut tells if the request lives on all the same: the bridge had
// no room and the request is parked for it, or the binding was gone and the
// request chooses again. If it does not, the status is the reason the frame
// cannot be sent.
static oserr_t
__BeginFrame(
    _In_  NetOutput_t* output,
    _In_  uint32_t     slot,
    _In_  uint64_t     now,
    _Out_ NetFrame_t*  frameOut,
    _Out_ bool*        requestLivesOut)
{
    NetOutputRecord_t* record = &output->Records[slot];
    oserr_t            oserr;

    *requestLivesOut = false;
    oserr = output->Config.BeginFrame(
        output->Config.FrameContext,
        &record->Choice.Path.Binding,
        record->Class,
        frameOut
    );
    if (oserr == OS_EOK) {
        return OS_EOK;
    }

    if (oserr == OS_EBUSY) {
        NetOutputPark(output, record, NET_OUTPUT_RECORD_WAIT_CAPACITY, now);
        *requestLivesOut = true;
        return oserr;
    }

    // The binding was detached, replaced or cannot send, and the tables may
    // not show it yet. No frame was sent, so another choice can be tried.
    *requestLivesOut = NetOutputChooseAgainAfterRefusal(output, slot, oserr, now);
    return oserr;
}

// Gives up the open frame of an attempt that cannot finish it. The request
// ends with the error of the step that failed, so a failure of the abort is
// only logged.
static void
__AbortFrame(
    _In_    NetOutput_t* output,
    _In_    uint32_t     slot,
    _InOut_ NetFrame_t*  frame)
{
    oserr_t oserr;

    output->Stats.FramesAborted++;
    oserr = output->Config.AbortFrame(output->Config.FrameContext, frame);
    if (oserr != OS_EOK) {
        ERROR("NET-OUTPUT: aborting the frame of request slot %u failed: %u", slot, oserr);
    }
}

// Step 4. Runs the builder, which appends the link header and the IP header,
// and checks what it wrote. Options and extension headers are only known
// after the builder ran, so the path MTU is applied here to the IP header it
// wrote and the segment that follows, before any byte of the segment is
// copied.
// Returns OS_EOK, the error of the builder, OS_EINVALPARAMS for a link header
// that is longer than what the builder wrote, or OS_EMSGSIZE for an IP packet
// that does not fit the MTU.
static oserr_t
__WriteHeaders(
    _In_    NetOutput_t*                 output,
    _In_    uint32_t                     slot,
    _In_    uint64_t                     now,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame)
{
    const NetOutputFamilyFunctions_t* functions;
    NetOutputRecord_t*                record = &output->Records[slot];
    uint32_t                          linkHeaderSize = 0;
    uint32_t                          headersSize;
    uint32_t                          ipHeaderSize;
    uint32_t                          mtu = record->Choice.EffectiveMtu;
    oserr_t                           oserr;

    // __SelectRequestChoice checked that the family has a builder.
    functions = NetOutputGetFamilyFunctions(output, record->Request.Target.Destination.Family);
    oserr = functions->Build(functions->BuildContext, now, input, frame, &linkHeaderSize);
    if (oserr != OS_EOK) {
        return oserr;
    }

    headersSize = NetFrameGetLength(frame);
    if (linkHeaderSize > headersSize) {
        WARNING("NET-OUTPUT: the builder of request slot %u reported %u bytes of link header in %u bytes of headers",
                slot, linkHeaderSize, headersSize);
        return OS_EINVALPARAMS;
    }

    // The IP packet is the frame without the link header that the builder
    // reported. The comparison is written without a sum, so it cannot wrap
    // around.
    ipHeaderSize = headersSize - linkHeaderSize;
    if (ipHeaderSize > mtu || record->SegmentLength > mtu - ipHeaderSize) {
        return OS_EMSGSIZE;
    }
    return OS_EOK;
}

// Step 5. Appends the transport segment to the frame: the WriteSegment
// function of the request does it, or the payload is copied as it is. The
// IP header that step 4 wrote names the length of the segment, so the bytes
// that were appended are counted afterwards.
// Returns OS_EOK, the error of WriteSegment or of the copy, or
// OS_EINVALPARAMS for a segment of another length than the request named.
static oserr_t
__WriteSegment(
    _In_    NetOutput_t*                 output,
    _In_    uint32_t                     slot,
    _In_    uint64_t                     now,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame)
{
    NetOutputRecord_t* record = &output->Records[slot];
    uint32_t           headersSize = NetFrameGetLength(frame);
    uint32_t           written;
    oserr_t            oserr;

    if (record->Request.WriteSegment != NULL) {
        oserr = record->Request.WriteSegment(
            record->Request.WriteSegmentContext,
            now,
            output->Packets,
            input,
            frame
        );
    } else {
        // Without a WriteSegment function the payload already is the segment.
        oserr = NetFrameAppendPacket(output->Packets, frame, &record->Payload, 0, record->PayloadLength);
    }
    if (oserr != OS_EOK) {
        return oserr;
    }

    written = NetFrameGetLength(frame) - headersSize;
    if (written != record->SegmentLength) {
        WARNING("NET-OUTPUT: the segment of request slot %u has %u bytes, and the request named %u",
                slot, written, record->SegmentLength);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Step 6. Hands the written frame to the bridge. The frame has ended when
// this returns, whatever the outcome is.
// Returns OS_EOK if the request lives on: the bridge took the frame and the
// request is COMMITTED, or the binding was gone and the request chooses
// again. Any other status is the reason the frame cannot be sent.
static oserr_t
__CommitFrame(
    _In_    NetOutput_t* output,
    _In_    uint32_t     slot,
    _In_    uint64_t     now,
    _InOut_ NetFrame_t*  frame)
{
    NetOutputRecord_t* record = &output->Records[slot];
    oserr_t            oserr;

    oserr = output->Config.CommitFrame(output->Config.FrameContext, frame, NetOutputMakeTxCookie(record, slot));
    if (oserr == OS_EOK) {
        output->Stats.Committed++;
        record->State = NET_OUTPUT_RECORD_COMMITTED;
        return OS_EOK;
    }

    // The adapter was stopped or replaced after the frame began. The frame
    // never left, so another choice can be tried.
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
    NetFrame_t            frame;
    bool                  requestLives;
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

    // The choice is complete. This is what the builder and WriteSegment get
    // to see.
    input.Choice = &record->Choice;
    input.Destination = &record->Request.Target.Destination;
    input.Protocol = record->Request.Protocol;
    input.Class = record->Class;
    input.Ip = record->Request.Ip;
    input.Payload = record->Payload;
    input.SegmentLength = record->SegmentLength;

    // The adapter slot is only taken now, when nothing can make the request
    // wait any more. A refusal leaves no frame behind.
    oserr = __BeginFrame(output, slot, now, &frame, &requestLives);
    if (oserr != OS_EOK) {
        return requestLives ? OS_EOK : oserr;
    }

    oserr = __WriteHeaders(output, slot, now, &input, &frame);
    if (oserr != OS_EOK) {
        __AbortFrame(output, slot, &frame);
        return oserr;
    }

    oserr = __WriteSegment(output, slot, now, &input, &frame);
    if (oserr != OS_EOK) {
        __AbortFrame(output, slot, &frame);
        return oserr;
    }
    return __CommitFrame(output, slot, now, &frame);
}
