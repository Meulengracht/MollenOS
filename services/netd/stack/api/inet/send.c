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
 * Sending from the send pipes of the Internet sockets. Everything here runs on
 * the stack worker.
 *
 * A packet in a send pipe is a struct packethdr, an address of addresslen
 * bytes, control data of controllen bytes and payloadlen bytes of payload, as
 * the client writes it (librt/libos/services/net.c). The worker copies the
 * header and the address into its own memory and checks them there, so the
 * client cannot change them after the check. The payload stays in the pipe:
 * its one or two spans (streambuffer_packet_spans) go to
 * NetUdpSocketSendBytes, which copies it straight into the adapter slot, or
 * into a packet if the datagram has to wait. The packet is ended right after,
 * which gives the space back to the client.
 *
 * Room. A socket has at most SendsPerSocket datagrams in UDP. When it has
 * that many, or UDP has no room, the datagram that was taken stays in the
 * pipe, not ended, and the socket waits in WaitMask. The end of any datagram
 * marks the waiting sockets ready again, since room in UDP is shared by all
 * sockets. A socket without a datagram in flight has no end to wait for, so
 * its datagram is dropped instead.
 */

#include "inet-private.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <string.h>

// Reads packets without waiting. The stack worker never blocks.
static streambuffer_rw_options_t g_noBlock = { .flags = STREAMBUFFER_NO_BLOCK };

// Moves the read context of a packet past bytes that are not used.
static void
__Skip(
    _InOut_ streambuffer_packet_ctx_t* packet,
    _In_    size_t                     length)
{
    streambuffer_span_t spans[2];

    (void)streambuffer_packet_spans(packet, length, spans);
}

// Checks that the three header lengths sum to the bytes following packethdr.
// Fields come from the client, so they are summed as unsigned integers with
// overflow checks. Negative signed values cast to large unsigned integers that
// overflow or exceed length and fail the same check.
static bool
__LengthsAreValid(
    _In_ const struct packethdr* header,
    _In_ size_t                  length)
{
    uintmax_t sum;

    if (__builtin_add_overflow((uintmax_t)header->addresslen, (uintmax_t)header->controllen, &sum) ||
        __builtin_add_overflow(sum, (uintmax_t)header->payloadlen, &sum)) {
        return false;
    }
    return sum == length - sizeof(struct packethdr);
}

// Reads the address of a datagram into a struct sockaddr of the worker and
// converts it. Returns OS_EOK, OS_EPROTOCOL for an address too short to name
// a host, or OS_EAFNOSUPPORT for another family than AF_INET.
static oserr_t
__ReadDestination(
    _InOut_ streambuffer_packet_ctx_t* packet,
    _In_    size_t                     length,
    _Out_   NetInetDatagram_t*         datagramOut)
{
    struct sockaddr address;
    size_t          copied = length < sizeof(address) ? length : sizeof(address);
    const uint8_t*  data = (const uint8_t*)address.sa_data;

    streambuffer_read_packet_data(&address, copied, packet);
    __Skip(packet, length - copied);
    if (length < NET_INET_SOCKADDR_MIN) {
        return OS_EPROTOCOL;
    }
    if (address.sa_family != AF_INET) {
        return OS_EAFNOSUPPORT;
    }
    NetAddressFromIpv4(&data[NET_INET_SOCKADDR_ADDRESS], &datagramOut->Destination);
    datagramOut->Port = DDKReadBe16(&data[NET_INET_SOCKADDR_PORT]);
    return OS_EOK;
}

// Takes the next packet of a send pipe and reads what comes before its
// payload. Returns OS_EOK with the datagram, OS_ENOENT for an empty pipe,
// OS_EPROTOCOL for a packet that is not a datagram, or OS_EAFNOSUPPORT for an
// address of another family. On every result but OS_EOK and OS_ENOENT the
// packet is taken, and the caller ends it.
static oserr_t
__TakeDatagram(
    _In_  NetInetRecord_t*   record,
    _Out_ NetInetDatagram_t* datagramOut)
{
    struct packethdr header;
    size_t           length;
    oserr_t          oserr;

    memset(datagramOut, 0, sizeof(*datagramOut));
    length = streambuffer_read_packet_start(record->Send.Stream, &g_noBlock, &datagramOut->Packet);
    if (length == 0) {
        return OS_ENOENT;
    }
    if (length < sizeof(header)) {
        return OS_EPROTOCOL;
    }
    streambuffer_read_packet_data(&header, sizeof(header), &datagramOut->Packet);
    if (!__LengthsAreValid(&header, length)) {
        return OS_EPROTOCOL;
    }

    // Without an address the datagram goes to the peer of a connected socket.
    // The destination field of the header names a local socket and is not
    // used for Internet sockets.
    if (header.addresslen != 0) {
        oserr = __ReadDestination(&datagramOut->Packet, (size_t)header.addresslen, datagramOut);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    __Skip(&datagramOut->Packet, (size_t)header.controllen);
    datagramOut->Length = (uint32_t)header.payloadlen;
    return OS_EOK;
}

// Ends the packet of a datagram, which gives its space in the pipe back and
// wakes a client that waits for room.
static void
__EndDatagram(
    _InOut_ NetInetDatagram_t* datagram)
{
    streambuffer_read_packet_end(&datagram->Packet);
}

static void
__Drop(
    _In_    NetInet_t*           inet,
    _In_    NetInetRecord_t*     record,
    _InOut_ NetInetDatagram_t*   datagram,
    _In_    enum NetInetSendDrop reason,
    _In_    oserr_t              status)
{
    inet->Stats.SendDropped[reason]++;
    if (status != OS_EOK) {
        atomic_store(&record->LastError, status);
    }
    record->Udp.HeldState = NET_INET_HELD_NONE;
    __EndDatagram(datagram);
}

// Hands one datagram to UDP, with its payload in the spans of the pipe. The
// read context of the datagram is copied first, so a datagram that has to
// wait still points at its payload. Returns the result of
// NetUdpSocketSendBytes.
static oserr_t
__SendDatagram(
    _In_ NetInet_t*               inet,
    _In_ NetInetRecord_t*         record,
    _In_ const NetInetDatagram_t* datagram,
    _In_ uint64_t                 now)
{
    streambuffer_packet_ctx_t packet = datagram->Packet;
    streambuffer_span_t       spans[2];
    NetUdpSpan_t              payload[2];
    int                       count;
    int                       i;
    oserr_t                   oserr;

    count = streambuffer_packet_spans(&packet, datagram->Length, spans);
    for (i = 0; i < count; i++) {
        payload[i].Data = spans[i].data;
        payload[i].Length = (uint32_t)spans[i].length;
    }
    oserr = NetUdpSocketSendBytes(
        inet->Udp,
        &record->Udp.Socket,
        datagram->Destination.Family == NET_FAMILY_NONE ? NULL : &datagram->Destination,
        datagram->Port,
        payload,
        (uint32_t)count,
        0,
        now
    );
    NetInetPublishAddresses(inet, record);
    return oserr;
}

// Holds a datagram in the send pipe until an in-flight send completes and
// frees capacity. If the datagram was already held, keeps the existing state.
static void
__Hold(
    _In_ NetInet_t*               inet,
    _In_ NetInetRecord_t*         record,
    _In_ const NetInetDatagram_t* datagram)
{
    uint32_t slot = (uint32_t)(record - inet->Records);

    if (record->Udp.HeldState == NET_INET_HELD_NONE) {
        record->Udp.Held = *datagram;
        record->Udp.HeldState = NET_INET_HELD_DATAGRAM;
        inet->Stats.SendsHeld++;
    }
    inet->WaitMask |= NetInetBit(slot);
}

// Returns the previously held datagram, or reads the next packet from the send
// pipe. A held datagram remains held until sent or dropped. Returns the same
// statuses as __TakeDatagram.
static oserr_t
__NextDatagram(
    _In_  NetInetRecord_t*   record,
    _Out_ NetInetDatagram_t* datagramOut)
{
    if (record->Udp.HeldState == NET_INET_HELD_DATAGRAM) {
        *datagramOut = record->Udp.Held;
        return OS_EOK;
    }
    return __TakeDatagram(record, datagramOut);
}

// Sends one datagram of a socket, or keeps it when there is no room. Returns
// true if the socket can go on with its next datagram, and false if it waits
// for room or its pipe is empty.
static bool
__SendOne(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now)
{
    NetInetDatagram_t datagram;
    oserr_t           oserr;

    oserr = __NextDatagram(record, &datagram);
    if (oserr == OS_ENOENT) {
        return false;
    }
    if (oserr == OS_EPROTOCOL) {
        __Drop(inet, record, &datagram, NET_INET_SEND_DROP_MALFORMED, OS_EOK);
        return true;
    }
    if (oserr != OS_EOK) {
        __Drop(inet, record, &datagram, NET_INET_SEND_DROP_REFUSED, oserr);
        return true;
    }

    if (record->Udp.SendsInFlight >= inet->Config.SendsPerSocket) {
        __Hold(inet, record, &datagram);
        return false;
    }
    oserr = NetInetEnsureUdpSocket(inet, record);
    if (oserr != OS_EOK) {
        __Drop(inet, record, &datagram, NET_INET_SEND_DROP_NO_SOCKET, oserr);
        return true;
    }
    // NetInetApplyBroadcast logged a failure, which only a fault can cause.
    oserr = NetInetApplyBroadcast(inet, record);
    if (oserr != OS_EOK) {
        __Drop(inet, record, &datagram, NET_INET_SEND_DROP_REFUSED, oserr);
        return true;
    }

    oserr = __SendDatagram(inet, record, &datagram, now);
    if (oserr == OS_EBUSY) {
        if (record->Udp.SendsInFlight == 0) {
            __Drop(inet, record, &datagram, NET_INET_SEND_DROP_NO_ROOM, oserr);
            return true;
        }
        __Hold(inet, record, &datagram);
        return false;
    }
    if (oserr != OS_EOK) {
        __Drop(inet, record, &datagram, NET_INET_SEND_DROP_REFUSED, oserr);
        return true;
    }

    // UDP read the payload before it returned, so the packet ends now.
    record->Udp.HeldState = NET_INET_HELD_NONE;
    __EndDatagram(&datagram);
    record->Udp.SendsInFlight++;
    inet->Stats.SendsAccepted++;

    return true;
}

void
NetInetSendFromPipe(
    _In_ NetInet_t* inet,
    _In_ uint32_t   slot,
    _In_ uint64_t   now)
{
    NetInetRecord_t* record = &inet->Records[slot];
    uint32_t         i;

    // A bit of a socket that was released since it was set.
    if (atomic_load_explicit(&record->State, memory_order_acquire) != NET_INET_RECORD_OPEN) {
        return;
    }
    if (!NetInetPipeIsUsable(inet, record, &record->Send)) {
        return;
    }

    for (i = 0; i < inet->Config.SendBudget; i++) {
        if (!__SendOne(inet, record, now)) {
            return;
        }
    }

    // The budget is used up and the pipe may have more. The socket goes to
    // the back, behind the others that are ready.
    atomic_fetch_or(&inet->ReadyMask, NetInetBit(slot));
}

void
NetInetOnSendCompleted(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    NetInetRecord_t* record = context;
    NetInet_t*       inet = record->Inet;

    record->Udp.SendsInFlight--;
    if (status == OS_EOK) {
        inet->Stats.SendsCompleted++;
    } else {
        // The client send call already returned, so store the failure for
        // NetInetSocketTakeError.
        inet->Stats.SendsFailed++;
        atomic_store(&record->LastError, status);
    }

    // Room in UDP is shared by every socket, so every waiting socket tries
    // again.
    if (inet->WaitMask != 0) {
        atomic_fetch_or(&inet->ReadyMask, inet->WaitMask);
        inet->WaitMask = 0;
    }
}
