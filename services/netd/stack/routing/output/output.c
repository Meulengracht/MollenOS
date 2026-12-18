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
 * IP output, the request engine. This file holds the request records and
 * everything that moves a request between its states: submit and cancel, the
 * waits and what ends them, transmit results, the work source functions and
 * quiesce.
 */

#include "output-private.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

// Cookies of requests carry this bit, so a transmit result with any other
// value is recognized as not one of the engine. The generation takes the 31
// bits below it, and the slot takes the low 32 bits.
#define __COOKIE_TAG        (1ULL << 63)
#define __MAX_GENERATION    0x7FFFFFFFU

// The largest flow label, which is an IPv6 field of 20 bits.
#define __MAX_FLOW_LABEL    0xFFFFFU

// What submit learns about a payload before it accepts the request.
typedef struct __PayloadInfo {
    NetPacketRef_t      Packet;
    enum NetPacketClass Class;
    uint32_t            Length;
} __PayloadInfo_t;

// Tells if a record holds a request. A free and a retired record hold none.
static bool
__IsLive(
    _In_ const NetOutputRecord_t* record)
{
    return record->State != NET_OUTPUT_RECORD_FREE && record->State != NET_OUTPUT_RECORD_RETIRED;
}

// Tells if a request is parked and waits for a neighbor or for the bridge.
static bool
__IsWaiting(
    _In_ const NetOutputRecord_t* record)
{
    return record->State == NET_OUTPUT_RECORD_WAIT_NEIGHBOR || record->State == NET_OUTPUT_RECORD_WAIT_CAPACITY;
}

// Tells if the bridge has the frame of a request, cancelled or not.
static bool
__IsCommitted(
    _In_ const NetOutputRecord_t* record)
{
    return record->State == NET_OUTPUT_RECORD_COMMITTED || record->State == NET_OUTPUT_RECORD_COMMITTED_CANCELLED;
}

/**
 * Creating, setting up and destroying the engine.
 */

// Checks the limits and the frame functions of a configuration. See
// NetOutputConfig_t for the rules of the control reserve.
static bool
__ConfigIsValid(
    _In_ const NetOutputConfig_t* config)
{
    if (config->MaxRequests == 0 || config->MaxBytes == 0 ||
        config->WaitNanoseconds == 0 || config->RetryNanoseconds == 0) {
        return false;
    }
    if (config->BeginFrame == NULL || config->CommitFrame == NULL || config->AbortFrame == NULL) {
        return false;
    }
    if (config->ControlRequests >= config->MaxRequests || config->ControlBytes >= config->MaxBytes) {
        return false;
    }
    // The two parts of the reserve are either both set or both zero.
    return (config->ControlRequests == 0) == (config->ControlBytes == 0);
}

oserr_t
NetOutputCreate(
    _In_  NetInterfaceTable_t*     interfaces,
    _In_  NetRouteTable_t*         routes,
    _In_  NetAddressTable_t*       addresses,
    _In_  NetPacketContext_t*      packets,
    _In_  const NetOutputConfig_t* config,
    _Out_ NetOutput_t**            outputOut)
{
    NetOutput_t* output;
    uint32_t     i;

    if (interfaces == NULL || routes == NULL || addresses == NULL || packets == NULL ||
        config == NULL || outputOut == NULL || !__ConfigIsValid(config)) {
        return OS_EINVALPARAMS;
    }

    output = calloc(1, sizeof(NetOutput_t));
    if (output == NULL) {
        ERROR("NET-OUTPUT: failed to allocate the output engine");
        return OS_EOOM;
    }
    output->Records = calloc(config->MaxRequests, sizeof(NetOutputRecord_t));
    if (output->Records == NULL) {
        ERROR("NET-OUTPUT: failed to allocate %u output requests", config->MaxRequests);
        free(output);
        return OS_EOOM;
    }
    output->Interfaces = interfaces;
    output->Routes = routes;
    output->Addresses = addresses;
    output->Packets = packets;
    output->Config = *config;
    output->State = NET_OUTPUT_ENGINE_ACCEPTING;

    // Generation zero marks an invalid cookie, so records start at the first
    // valid one. The records go on the free list back to front, so they are
    // handed out in slot order.
    NET_SLOT_FREE_LIST_INIT(&output->FreeRecords, "output request", output->Records, NextFree);
    for (i = config->MaxRequests; i > 0; i--) {
        output->Records[i - 1].Generation = NET_SLOT_FIRST_GENERATION;
        NetSlotFreeListPut(&output->FreeRecords, i - 1);
    }
    *outputOut = output;
    return OS_EOK;
}

// The first step of the three setters below. Finds the functions of an address
// family, so that a setter can put its function there. Returns NULL for a
// missing engine and for a family that cannot have functions. A setter reports
// both as OS_EINVALPARAMS.
static NetOutputFamilyFunctions_t*
__FunctionsToSet(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family)
{
    if (output == NULL) {
        return NULL;
    }
    return NetOutputGetFamilyFunctions(output, family);
}

oserr_t
NetOutputSetResolver(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family,
    _In_ NetOutputResolve_t    resolve,
    _In_ void*                 context)
{
    NetOutputFamilyFunctions_t* functions = __FunctionsToSet(output, family);

    if (functions == NULL || resolve == NULL) {
        return OS_EINVALPARAMS;
    }
    if (functions->Resolve != NULL) {
        return OS_EEXISTS;
    }
    functions->Resolve = resolve;
    functions->ResolveContext = context;
    return OS_EOK;
}

oserr_t
NetOutputSetBuilder(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family,
    _In_ NetOutputBuild_t      build,
    _In_ void*                 context)
{
    NetOutputFamilyFunctions_t* functions = __FunctionsToSet(output, family);

    if (functions == NULL || build == NULL) {
        return OS_EINVALPARAMS;
    }
    if (functions->Build != NULL) {
        return OS_EEXISTS;
    }
    functions->Build = build;
    functions->BuildContext = context;
    return OS_EOK;
}

oserr_t
NetOutputSetPathMtu(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family,
    _In_ NetOutputPathMtu_t    pathMtu,
    _In_ void*                 context)
{
    NetOutputFamilyFunctions_t* functions = __FunctionsToSet(output, family);

    if (functions == NULL || pathMtu == NULL) {
        return OS_EINVALPARAMS;
    }
    if (functions->PathMtu != NULL) {
        return OS_EEXISTS;
    }
    functions->PathMtu = pathMtu;
    functions->PathMtuContext = context;
    return OS_EOK;
}

oserr_t
NetOutputDestroy(
    _In_ NetOutput_t* output)
{
    if (output == NULL) {
        return OS_EINVALPARAMS;
    }

    if (output->Live.Requests != 0) {
        return OS_EBUSY;
    }

    free(output->Records);
    free(output);
    return OS_EOK;
}

/**
 * Choosing without a request.
 */

oserr_t
NetOutputQueryChoice(
    _In_  NetOutput_t*             output,
    _In_  const NetOutputTarget_t* target,
    _In_  uint64_t                 now,
    _Out_ NetOutputChoice_t*       choiceOut)
{
    NetOutputTarget_t resolved;
    oserr_t           oserr;

    if (output == NULL || target == NULL || choiceOut == NULL) {
        return OS_EINVALPARAMS;
    }
    
    resolved = *target;
    oserr = NetOutputResolveTarget(output->Interfaces, &resolved);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return NetOutputSelectChoiceWithMtu(output, &resolved, now, choiceOut);
}

/**
 * Request records, their charges and the end of a request.
 */

// Adds one request to the live usage of the engine and of its class.
static void
__Charge(
    _In_ NetOutput_t*        output,
    _In_ enum NetPacketClass packetClass,
    _In_ uint32_t            length)
{
    output->Live.Requests++;
    output->Live.Bytes += length;
    if (packetClass == NET_PACKET_CLASS_CONTROL) {
        output->Live.ControlRequests++;
        output->Live.ControlBytes += length;
    }
}

// Takes one request out of the live usage again. Every __Charge is matched by
// exactly one call of this function.
static void
__Refund(
    _In_ NetOutput_t*        output,
    _In_ enum NetPacketClass packetClass,
    _In_ uint32_t            length)
{
    output->Live.Requests--;
    output->Live.Bytes -= length;
    if (packetClass == NET_PACKET_CLASS_CONTROL) {
        output->Live.ControlRequests--;
        output->Live.ControlBytes -= length;
    }
}

void
NetOutputPark(
    _In_ NetOutput_t*              output,
    _In_ NetOutputRecord_t*        record,
    _In_ enum NetOutputRecordState state,
    _In_ uint64_t                  now)
{
    if (state == NET_OUTPUT_RECORD_WAIT_NEIGHBOR) {
        output->Stats.NeighborWaits++;
    } else {
        output->Stats.CapacityWaits++;
    }

    record->State = state;
    record->Woken = false;
    record->RetryAt = state == NET_OUTPUT_RECORD_WAIT_CAPACITY ? now + output->Config.RetryNanoseconds : NET_TIME_NONE;
    record->SourceChange = record->Choice.SourceChange;
    record->ParkedRoutes = NetRouteTableGetGeneration(output->Routes);
    record->ParkedInterfaces = NetInterfaceTableGetGeneration(output->Interfaces);
    record->ParkedAddresses = NetAddressTableGetGeneration(output->Addresses);
    record->WaitInterface = record->Choice.Path.Interface;
}

// Gives up the payload a request holds. A request with a Stash function that
// was committed without being stashed holds none.
static void
__ReleasePayload(
    _In_ NetOutput_t* output,
    _In_ NetOutputRecord_t* record)
{
    if (!NetPacketRefIsValid(&record->Payload)) {
        return;
    }
    NetPacketDiscard(output->Packets, &record->Payload, "NET-OUTPUT", "the payload of an output request");
}

// Clears a record and keeps its generation. The record is FREE afterwards,
// and the caller decides whether it goes back on the free list.
static void
__ClearRecord(
    _In_ NetOutputRecord_t* record)
{
    uint32_t generation = record->Generation;

    memset(record, 0, sizeof(*record));
    record->Generation = generation;
}

// Clears the record of a request that ended, gives it the next generation, so
// a reference or a cookie of the old request no longer matches, and puts it
// back on the free list.
static void
__FreeRecord(
    _In_ NetOutput_t* output,
    _In_ uint32_t     slot)
{
    NetOutputRecord_t* record = &output->Records[slot];

    __ClearRecord(record);

    // The cookie only has room for 31 bits of generation, which is less than
    // NetSlotFreeListRelease counts to. The limit is therefore checked here,
    // and a retired record stays off the free list.
    if (record->Generation >= __MAX_GENERATION) {
        record->State = NET_OUTPUT_RECORD_RETIRED;
        WARNING("NET-OUTPUT: request slot %u ran out of generations and is retired", slot);
        return;
    }
    record->Generation++;
    NetSlotFreeListPut(&output->FreeRecords, slot);
}

// Ends a request. The payload and the charges are given back before the
// completion function runs, so it can submit again.
static void
__Finish(
    _In_ NetOutput_t* output,
    _In_ uint32_t     slot,
    _In_ oserr_t      status)
{
    NetOutputRecord_t*    record = &output->Records[slot];
    NetOutputCompletion_t completion = record->Request.Completion;
    void*                 context = record->Request.CompletionContext;
    uint64_t              cookie = record->Request.Cookie;

    __ReleasePayload(output, record);
    __Refund(output, record->Class, record->PayloadLength);
    output->Stats.Completed++;
    __FreeRecord(output, slot);

    if (completion != NULL) {
        completion(context, cookie, status);
    }
}

/**
 * Submitting and cancelling.
 */

// Checks the parts of a request that do not depend on the state of the
// engine: the completion function and the IP header values.
static bool
__RequestIsValid(
    _In_ const NetOutputRequest_t* request)
{
    if (request->Completion == NULL) {
        return false;
    }

    // A WriteSegment function appends at least a transport header.
    if (request->WriteSegment != NULL && request->SegmentLength == 0) {
        return false;
    }

    // Without a payload packet only WriteSegment can append the payload.
    if (request->Stash != NULL && request->WriteSegment == NULL) {
        return false;
    }

    if (request->Ip.FlowLabel > __MAX_FLOW_LABEL ||
        (request->Target.Destination.Family == NET_FAMILY_IPV4 && request->Ip.FlowLabel != 0)) {
        return false;
    }

    return request->Ip.Fragmentation >= NET_OUTPUT_FRAGMENT_DEFAULT &&
           request->Ip.Fragmentation <= NET_OUTPUT_FRAGMENT_ALLOW;
}

oserr_t
NetOutputInspectPacket(
    _In_  NetOutput_t*          output,
    _In_  const NetPacketRef_t* packet,
    _Out_ enum NetPacketClass*  classOut,
    _Out_ uint32_t*             lengthOut)
{
    bool    sealed;
    oserr_t oserr;

    oserr = NetPacketIsSealed(output->Packets, packet, &sealed);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (!sealed) {
        return OS_EINVALPARAMS;
    }

    oserr = NetPacketGetClass(output->Packets, packet, classOut);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return NetPacketGetLength(output->Packets, packet, lengthOut);
}

// Reads what submit needs to know about a payload. See NetOutputInspectPacket
// for the checks and the errors. A request with a Stash function has no
// payload packet yet. It is a data request and is charged its segment.
static oserr_t
__InspectPayload(
    _In_  NetOutput_t*              output,
    _In_  const NetOutputRequest_t* request,
    _In_  const NetPacketRef_t*     payload,
    _Out_ __PayloadInfo_t*          infoOut)
{
    oserr_t oserr;

    if (request->Stash != NULL) {
        infoOut->Packet = NET_PACKET_REF_INVALID;
        infoOut->Class = NET_PACKET_CLASS_DATA;
        infoOut->Length = request->SegmentLength;
        return OS_EOK;
    }

    oserr = NetOutputInspectPacket(output, payload, &infoOut->Class, &infoOut->Length);
    if (oserr != OS_EOK) {
        return oserr;
    }
    infoOut->Packet = *payload;
    return OS_EOK;
}

// Counts the live requests of one class that are charged to an account.
static uint32_t
__CountAccount(
    _In_ NetOutput_t*        output,
    _In_ enum NetPacketClass packetClass,
    _In_ uint64_t            account)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < output->Config.MaxRequests; i++) {
        const NetOutputRecord_t* record = &output->Records[i];
        if (__IsLive(record) && record->Class == packetClass && record->Request.Account == account) {
            count++;
        }
    }
    return count;
}

// Tells if the limits allow one more request with this payload. Control
// requests only use the control reserve, and data only uses the rest. The
// limit per account is counted for each class on its own, and account zero
// has no limit.
static bool
__HasRoom(
    _In_ NetOutput_t*           output,
    _In_ const __PayloadInfo_t* payload,
    _In_ uint64_t               account)
{
    const NetOutputConfig_t*    config = &output->Config;
    const NetOutputLiveUsage_t* live = &output->Live;
    uint32_t                    liveCount;
    uint32_t                    liveBytes;
    uint32_t                    maxCount;
    uint32_t                    maxBytes;

    if (payload->Class == NET_PACKET_CLASS_CONTROL) {
        liveCount = live->ControlRequests;
        liveBytes = live->ControlBytes;
        maxCount = config->ControlRequests;
        maxBytes = config->ControlBytes;
    } else {
        liveCount = live->Requests - live->ControlRequests;
        liveBytes = live->Bytes - live->ControlBytes;
        maxCount = config->MaxRequests - config->ControlRequests;
        maxBytes = config->MaxBytes - config->ControlBytes;
    }
    if (liveCount >= maxCount || payload->Length > maxBytes - liveBytes) {
        return false;
    }
    if (config->MaxPerAccount == 0 || account == 0) {
        return true;
    }
    return __CountAccount(output, payload->Class, account) < config->MaxPerAccount;
}

// Fills a free record with a new request and charges it. The request starts
// in NET_OUTPUT_RECORD_CHOOSING, since it has not chosen anything yet.
static void
__SetupRecord(
    _In_ NetOutput_t*              output,
    _In_ uint32_t                  slot,
    _In_ const NetOutputRequest_t* request,
    _In_ const NetOutputTarget_t*  target,
    _In_ const __PayloadInfo_t*    payload,
    _In_ uint64_t                  now)
{
    NetOutputRecord_t* record = &output->Records[slot];

    record->State = NET_OUTPUT_RECORD_CHOOSING;
    record->Request = *request;
    record->Request.Target = *target;
    record->Payload = payload->Packet;
    record->Class = payload->Class;
    record->PayloadLength = payload->Length;
    record->SegmentLength = request->WriteSegment != NULL ? request->SegmentLength : payload->Length;
    record->Sequence = output->NextSequence++;
    record->Deadline = now + output->Config.WaitNanoseconds;
    record->Reselections = 0;
    __Charge(output, payload->Class, payload->Length);
}

// Takes back a record whose first attempt failed and puts it back on the free
// list. The request was never accepted, so no completion runs and the payload
// stays with the caller. The generation is kept, because nobody got a
// reference to this request.
static void
__DropRecord(
    _In_ NetOutput_t* output,
    _In_ uint32_t     slot)
{
    NetOutputRecord_t* record = &output->Records[slot];

    __Refund(output, record->Class, record->PayloadLength);
    output->Stats.Refused++;
    __ClearRecord(record);
    NetSlotFreeListPut(&output->FreeRecords, slot);
}

// Copies the payload of a request with a Stash function into a packet, after
// its first attempt left it waiting or choosing again. The memory of the
// sender is gone once submit returns, so every later attempt needs the
// packet. Returns OS_EOK, the error of Stash, or OS_EINVALPARAMS for a packet
// that is not a sealed data packet. On an error nothing is kept and the
// caller drops the request.
static oserr_t
__StashPayload(
    _In_ NetOutput_t* output,
    _In_ uint32_t     slot)
{
    NetOutputRecord_t*  record = &output->Records[slot];
    NetPacketRef_t      packet = NET_PACKET_REF_INVALID;
    enum NetPacketClass packetClass;
    uint32_t            length;
    oserr_t             oserr;

    oserr = record->Request.Stash(record->Request.WriteSegmentContext, output->Packets, &packet);
    if (oserr != OS_EOK) {
        WARNING("NET-OUTPUT: stashing the payload of request slot %u failed: %u", slot, oserr);
        if (NetPacketRefIsValid(&packet)) {
            NetPacketDiscard(output->Packets, &packet, "NET-OUTPUT", "a payload whose stash failed");
        }
        return oserr;
    }

    // The request was charged as a data request, so the packet must be one.
    oserr = NetOutputInspectPacket(output, &packet, &packetClass, &length);
    if (oserr != OS_EOK || packetClass != NET_PACKET_CLASS_DATA) {
        ERROR("NET-OUTPUT: the stash of request slot %u gave no sealed data packet: %u", slot, oserr);
        if (NetPacketRefIsValid(&packet)) {
            NetPacketDiscard(output->Packets, &packet, "NET-OUTPUT", "a stashed payload that was refused");
        }
        return OS_EINVALPARAMS;
    }

    record->Payload = packet;
    output->Stats.Stashed++;
    return OS_EOK;
}

oserr_t
NetOutputSubmit(
    _In_    NetOutput_t*              output,
    _In_    const NetOutputRequest_t* request,
    _InOut_ NetPacketRef_t*           payload,
    _In_    uint64_t                  now,
    _Out_   NetOutputRef_t*           refOut)
{
    NetOutputTarget_t target;
    __PayloadInfo_t   info;
    uint32_t          slot;
    oserr_t           oserr;

    if (refOut != NULL) {
        *refOut = NET_OUTPUT_REF_INVALID;
    }
    if (output == NULL || request == NULL || !__RequestIsValid(request)) {
        return OS_EINVALPARAMS;
    }
    // A request with a Stash function takes no payload packet, and every
    // other request needs one.
    if ((payload == NULL) != (request->Stash != NULL)) {
        return OS_EINVALPARAMS;
    }
    if (output->State == NET_OUTPUT_ENGINE_QUIESCED) {
        return OS_ENOTCONNECTED;
    }

    oserr = __InspectPayload(output, request, payload, &info);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The zones are resolved once, here. From now on the request holds the
    // interface and the zone, whatever happens to the zone table later.
    target = request->Target;
    oserr = NetOutputResolveTarget(output->Interfaces, &target);
    if (oserr != OS_EOK) {
        output->Stats.Refused++;
        return oserr;
    }

    // The request needs a record, and room for its bytes and on its account.
    // The record is only taken once all of that is known.
    if (NetSlotFreeListIsEmpty(&output->FreeRecords) || !__HasRoom(output, &info, request->Account)) {
        output->Stats.Refused++;
        return OS_EBUSY;
    }
    if (!NetSlotFreeListTake(&output->FreeRecords, &slot)) {
        // The list was checked above, so this means the engine is inconsistent.
        ERROR("NET-OUTPUT: the free list of request records is empty after it was checked");
        output->Stats.Refused++;
        return OS_EBUSY;
    }

    // The record is set up and charged before the first attempt, because the
    // functions of the attempt may submit requests of their own. Those must see
    // this record as taken.
    __SetupRecord(output, slot, request, &target, &info, now);
    oserr = NetOutputAttempt(output, slot, now);
    if (oserr != OS_EOK) {
        __DropRecord(output, slot);
        return oserr;
    }

    // A request that has to try again later needs its payload in a packet,
    // since the memory of the sender is only valid during this call. One
    // that is committed is not stashed, which keeps the fast path free of
    // the copy.
    if (request->Stash != NULL && output->Records[slot].State != NET_OUTPUT_RECORD_COMMITTED) {
        oserr = __StashPayload(output, slot);
        if (oserr != OS_EOK) {
            __DropRecord(output, slot);
            return oserr;
        }
    }

    output->Stats.Accepted++;
    if (refOut != NULL) {
        refOut->Slot = slot;
        refOut->Generation = output->Records[slot].Generation;
    }
    if (payload != NULL) {
        *payload = NET_PACKET_REF_INVALID;
    }
    return OS_EOK;
}

oserr_t
NetOutputCancel(
    _In_ NetOutput_t*          output,
    _In_ const NetOutputRef_t* ref)
{
    NetOutputRecord_t* record;

    if (output == NULL || !NetOutputRefIsValid(ref)) {
        return OS_EINVALPARAMS;
    }
    if (!NetSlotIsInRange(ref->Slot, ref->Generation, output->Config.MaxRequests)) {
        return OS_ENOENT;
    }
    record = &output->Records[ref->Slot];
    if (!__IsLive(record) || record->Generation != ref->Generation) {
        return OS_ENOENT;
    }

    // The bridge has the frame and may still send it. The request stays until
    // the transmit result arrives, and only loses the right to choose again.
    if (__IsCommitted(record)) {
        record->State = NET_OUTPUT_RECORD_COMMITTED_CANCELLED;
        return OS_EINPROGRESS;
    }
    __Finish(output, ref->Slot, OS_ECANCELLED);
    return OS_EOK;
}

/**
 * Transmit results and wake-ups.
 */

uint64_t
NetOutputMakeTxCookie(
    _In_ const NetOutputRecord_t* record,
    _In_ uint32_t                 slot)
{
    return __COOKIE_TAG | ((uint64_t)record->Generation << 32) | slot;
}

// Tells if a cookie was made by NetOutputMakeTxCookie. Every such cookie
// carries the tag, so a result with any other value is counted as stale.
static bool
__IsTxCookie(
    _In_ uint64_t cookie)
{
    return (cookie & __COOKIE_TAG) != 0;
}

// Wakes every request that waits for room in the bridge.
static void
__WakeCapacityWaits(
    _In_ NetOutput_t* output)
{
    uint32_t i;

    for (i = 0; i < output->Config.MaxRequests; i++) {
        if (output->Records[i].State == NET_OUTPUT_RECORD_WAIT_CAPACITY) {
            output->Records[i].Woken = true;
        }
    }
}

// Tells if a status says that a frame never left: the binding it was built
// for is gone (OS_ENOENT) or not usable (OS_ENOTCONNECTED). The request may
// then send again without the risk of a second copy on the wire.
static bool
__IsNeverLeftStatus(
    _In_ oserr_t status)
{
    return status == OS_ENOENT || status == OS_ENOTCONNECTED;
}

// Tells if a request may choose again now: the engine still takes work and
// the request has reselections left.
static bool
__HasReselectionsLeft(
    _In_ NetOutput_t*             output,
    _In_ const NetOutputRecord_t* record)
{
    return output->State == NET_OUTPUT_ENGINE_ACCEPTING &&
           record->Reselections < output->Config.MaxReselections;
}

// Tells if a transmit result voids the commit of a request. That takes a
// status that says the frame never left. A request that was cancelled, an
// engine that is quiesced, a request that has used up its reselections and a
// request without a payload to build the frame from again take the result as
// final instead.
static bool
__MayChooseAgain(
    _In_ NetOutput_t*             output,
    _In_ const NetOutputRecord_t* record,
    _In_ oserr_t                  status)
{
    return __IsNeverLeftStatus(status) &&
           record->State == NET_OUTPUT_RECORD_COMMITTED &&
           __HasReselectionsLeft(output, record) &&
           NetPacketRefIsValid(&record->Payload);
}

bool
NetOutputChooseAgainAfterRefusal(
    _In_ NetOutput_t* output,
    _In_ uint32_t     slot,
    _In_ oserr_t      status,
    _In_ uint64_t     now)
{
    NetOutputRecord_t* record = &output->Records[slot];

    if (!__IsNeverLeftStatus(status) || !__HasReselectionsLeft(output, record)) {
        return false;
    }

    // Nothing was committed, so there is no commit to void. The request only
    // gets a new wait time and chooses from scratch on its next run.
    record->Reselections++;
    record->State = NET_OUTPUT_RECORD_CHOOSING;
    record->Deadline = now + output->Config.WaitNanoseconds;
    output->Stats.FramesRefused++;
    WARNING("NET-OUTPUT: the bridge refused the frame of request slot %u (reselection %u of %u): %u",
            slot, record->Reselections, output->Config.MaxReselections, status);
    return true;
}

void
NetOutputOnTransmitted(
    _In_ NetOutput_t* output,
    _In_ uint64_t     cookie,
    _In_ oserr_t      status,
    _In_ uint64_t     now)
{
    uint32_t           slot = (uint32_t)cookie;
    uint32_t           generation = (uint32_t)((cookie & ~__COOKIE_TAG) >> 32);
    NetOutputRecord_t* record;

    if (!__IsTxCookie(cookie) || !NetSlotIsInRange(slot, generation, output->Config.MaxRequests)) {
        output->Stats.StaleResults++;
        return;
    }
    record = &output->Records[slot];
    if (!__IsCommitted(record) || record->Generation != generation) {
        output->Stats.StaleResults++;
        return;
    }

    // A transmit finished, so a request that found the bridge full can try again.
    __WakeCapacityWaits(output);

    // The frame never left. The commit is void, and the request chooses again
    // with a new wait time.
    if (__MayChooseAgain(output, record, status)) {
        record->Reselections++;
        record->State = NET_OUTPUT_RECORD_CHOOSING;
        record->Deadline = now + output->Config.WaitNanoseconds;
        output->Stats.CommitsVoided++;
        WARNING("NET-OUTPUT: the frame of request slot %u never left, commit voided (reselection %u of %u): %u",
                slot, record->Reselections, output->Config.MaxReselections, status);
        return;
    }

    // A request that was committed straight from the memory of its sender
    // has nothing to build the frame from again, so the frame is lost.
    if (__IsNeverLeftStatus(status) && !NetPacketRefIsValid(&record->Payload)) {
        output->Stats.UnsentWithoutPayload++;
        WARNING("NET-OUTPUT: the frame of request slot %u never left and its payload was not kept: %u",
                slot, status);
    }
    __Finish(output, slot, status);
}

void
NetOutputNeighborChanged(
    _In_ NetOutput_t*             output,
    _In_ const NetInterfaceRef_t* interfaceRef)
{
    uint32_t i;

    for (i = 0; i < output->Config.MaxRequests; i++) {
        NetOutputRecord_t* record = &output->Records[i];
        if (record->State == NET_OUTPUT_RECORD_WAIT_NEIGHBOR &&
            (interfaceRef == NULL || NetInterfaceRefEquals(&record->WaitInterface, interfaceRef))) {
            record->Woken = true;
        }
    }
}

/**
 * The work source.
 */

// Tells if a request should run now. A request that has to choose again is
// always ready. A parked request is ready when it was woken, when one of its
// times has passed, or when a table changed since it parked.
static bool
__IsReady(
    _In_ NetOutput_t*             output,
    _In_ const NetOutputRecord_t* record,
    _In_ uint64_t                 now)
{
    if (record->State == NET_OUTPUT_RECORD_CHOOSING) {
        return true;
    }
    if (!__IsWaiting(record)) {
        return false;
    }
    return record->Woken ||
           now >= record->Deadline ||
           (record->RetryAt != NET_TIME_NONE && now >= record->RetryAt) ||
           (record->SourceChange != NET_TIME_NONE && now >= record->SourceChange) ||
           record->ParkedRoutes != NetRouteTableGetGeneration(output->Routes) ||
           record->ParkedInterfaces != NetInterfaceTableGetGeneration(output->Interfaces) ||
           record->ParkedAddresses != NetAddressTableGetGeneration(output->Addresses);
}

// Tells if a request is ready at time now.
static bool
__OutputHasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetOutput_t* output = context;
    uint32_t     i;

    for (i = 0; i < output->Config.MaxRequests; i++) {
        if (__IsReady(output, &output->Records[i], now)) {
            return true;
        }
    }
    return false;
}

// Returns the slot of the ready request that runs next, or NET_SLOT_NONE.
// Within a packet class the request that was submitted first goes first, so
// requests keep their order. When requests of both classes are ready, control
// and data take turns, starting with control. No frame waits in the bridge,
// so this is where a control request, such as an ACK, gets ahead of the data
// that waits for the same adapter, and where a flood of control requests is
// kept from holding the data back.
static uint32_t
__FindNextReady(
    _In_ NetOutput_t* output,
    _In_ uint64_t     now)
{
    uint32_t oldest[NET_PACKET_CLASS_COUNT] = { NET_SLOT_NONE, NET_SLOT_NONE };
    uint32_t i;

    for (i = 0; i < output->Config.MaxRequests; i++) {
        const NetOutputRecord_t* candidate = &output->Records[i];
        uint32_t*                current;

        if (!__IsReady(output, candidate, now)) {
            continue;
        }
        // The class of a live request is one of the two, since submit checked
        // its payload.
        current = &oldest[candidate->Class];
        if (*current == NET_SLOT_NONE || candidate->Sequence < output->Records[*current].Sequence) {
            *current = i;
        }
    }

    if (oldest[NET_PACKET_CLASS_CONTROL] == NET_SLOT_NONE) {
        return oldest[NET_PACKET_CLASS_DATA];
    }
    if (oldest[NET_PACKET_CLASS_DATA] == NET_SLOT_NONE) {
        return oldest[NET_PACKET_CLASS_CONTROL];
    }
    return output->LastRunClass == NET_PACKET_CLASS_CONTROL ?
           oldest[NET_PACKET_CLASS_DATA] : oldest[NET_PACKET_CLASS_CONTROL];
}

// Ends a parked request whose wait time is over. A neighbor that never
// answered means the host cannot be reached, and a bridge that never had room
// means the request timed out.
static void
__TimeOut(
    _In_ NetOutput_t* output,
    _In_ uint32_t     slot)
{
    bool    neighbor = output->Records[slot].State == NET_OUTPUT_RECORD_WAIT_NEIGHBOR;
    oserr_t status = neighbor ? OS_EHOSTUNREACHABLE : OS_ETIMEOUT;

    output->Stats.TimedOut++;
    WARNING("NET-OUTPUT: request slot %u timed out waiting for %s: %u",
            slot, neighbor ? "a neighbor" : "room in the bridge", status);
    __Finish(output, slot, status);
}

// Handles the ready request that is next in turn (__FindNextReady): it times
// out, or it makes one attempt to send.
static void
__OutputRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetOutput_t*       output = context;
    NetOutputRecord_t* record;
    uint32_t           slot;
    oserr_t            oserr;

    slot = __FindNextReady(output, now);
    if (slot == NET_SLOT_NONE) {
        return;
    }
    record = &output->Records[slot];
    output->LastRunClass = record->Class;

    // The deadline only counts for a parked request. A request that chooses
    // again got a new one when its commit was voided.
    if (__IsWaiting(record) && now >= record->Deadline) {
        __TimeOut(output, slot);
        return;
    }

    if (record->State == NET_OUTPUT_RECORD_CHOOSING) {
        output->Stats.Reselections++;
    }

    // An attempt that does not fail leaves the request committed or parked.
    oserr = NetOutputAttempt(output, slot, now);
    if (oserr != OS_EOK) {
        __Finish(output, slot, oserr);
    }
}

// The earliest time at which a waiting request becomes ready, or
// NET_TIME_NONE.
static uint64_t
__OutputNextDeadline(
    _In_ void* context)
{
    NetOutput_t* output = context;
    uint64_t     next = NET_TIME_NONE;
    uint32_t     i;

    // NET_TIME_NONE is the largest time, so a time that is not set never wins.
    for (i = 0; i < output->Config.MaxRequests; i++) {
        const NetOutputRecord_t* record = &output->Records[i];
        if (!__IsWaiting(record)) {
            continue;
        }
        if (record->Deadline < next) {
            next = record->Deadline;
        }
        if (record->RetryAt < next) {
            next = record->RetryAt;
        }
        if (record->SourceChange < next) {
            next = record->SourceChange;
        }
    }
    return next;
}

void
NetOutputGetWorkSource(
    _In_  NetOutput_t*          output,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    *sourceOut = (NetSchedulerSource_t) {
        .Context = output,
        .HasWork = __OutputHasWork,
        .RunOne = __OutputRunOne,
        .NextDeadline = __OutputNextDeadline
    };
}

/**
 * Shutdown and statistics.
 */

void
NetOutputQuiesce(
    _In_ NetOutput_t* output)
{
    uint32_t i;

    // A committed request is left alone. Its frame is with the bridge, and it
    // ends when the transmit result arrives.
    output->State = NET_OUTPUT_ENGINE_QUIESCED;
    for (i = 0; i < output->Config.MaxRequests; i++) {
        const NetOutputRecord_t* record = &output->Records[i];
        if (__IsLive(record) && !__IsCommitted(record)) {
            __Finish(output, i, OS_ECANCELLED);
        }
    }
}

bool
NetOutputIsIdle(
    _In_ NetOutput_t* output)
{
    return output->Live.Requests == 0;
}

void
NetOutputGetStats(
    _In_  NetOutput_t*      output,
    _Out_ NetOutputStats_t* statsOut)
{
    // The live fields are a copy of the usage the engine works with. They are
    // only filled in here, so nothing in the engine depends on the statistics.
    *statsOut = output->Stats;
    statsOut->LiveRequests = output->Live.Requests;
    statsOut->LiveBytes = output->Live.Bytes;
    statsOut->ControlLiveRequests = output->Live.ControlRequests;
    statsOut->ControlLiveBytes = output->Live.ControlBytes;
}
