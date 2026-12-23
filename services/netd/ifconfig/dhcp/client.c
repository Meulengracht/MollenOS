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
 * Pure DHCPv4 client core: state machine, retransmission timers and reply
 * handling. See client.h for the public interface.
 *
 * A state that sends (SELECTING, REQUESTING, RENEWING and REBINDING) sends
 * its first message when it is entered, and then again each time its timer
 * fires, until a reply or the end of the state moves the client on. REBOOTING
 * does the same, but holds its first message back for a moment.
 *
 * An installed lease can outlast its states. After a check that no server
 * answered, the client looks for a new lease in SELECTING and REQUESTING while
 * the old one stays installed. The one timer then fires for the next message or
 * for the end of the old lease, whichever comes first. T1 and T2 only count in
 * BOUND and RENEWING, so the old lease starts no second exchange.
 */

#include "client-private.h"
#include <ddk/utils.h>
#include <string.h>

#define __NANOSECONDS_PER_MILLISECOND 1000000ULL

// Retransmission in SELECTING and REQUESTING (RFC 2131 section 4.1): the
// first after 4 seconds, then twice as long each time up to 64 seconds, and
// each delay moved by a random time between -1 and +1 seconds.
#define __FIRST_RETRANSMIT_SECONDS 4
#define __MAX_RETRANSMIT_SECONDS   64
#define __JITTER_MILLISECONDS      1000

// Random start delay before the first DISCOVER on an interface (0 to 1
// second). Shortened from the 1 to 10 seconds in RFC 2131 section 4.4.1 to
// avoid unnecessary boot delay.
#define __START_DELAY_MILLISECONDS 1000

// Number of REQUEST attempts in REQUESTING before falling back to DISCOVER
// (about one minute with backoff).
#define __REQUEST_ATTEMPTS 4

// Number of REQUEST attempts in REBOOTING before falling back to DISCOVER. A
// server that does not know the client stays silent (RFC 2131 section 4.3.2),
// so waiting longer rarely helps.
#define __CHECK_ATTEMPTS 2

// How long REBOOTING waits after LINK_UP before its first REQUEST. Each LINK_UP
// starts the wait again, so a link that goes up and down all the time gets at
// most one REQUEST per second.
#define __CHECK_HOLD NET_DHCP_NANOSECONDS_PER_SECOND

// How long INIT waits after a NAK: 1 second, then twice as long for each further
// NAK without a lease in between, up to 64 seconds. It keeps a server that
// offers an address and then refuses it from being asked at network speed.
#define __FIRST_NAK_SECONDS 1
#define __MAX_NAK_SECONDS   64

// RENEWING and REBINDING send again after half the time that is left, but
// never sooner than after 60 seconds (RFC 2131 section 4.4.5).
#define __MINIMUM_RENEW_WAIT (60 * NET_DHCP_NANOSECONDS_PER_SECOND)

// How long INIT waits before it starts again after a lease could not be
// applied to the tables. It keeps a server that hands out an unusable lease
// from being asked again and again at once. RFC 2131 section 3.1 uses the
// same ten seconds after a DHCPDECLINE.
#define __FAILURE_DELAY (10 * NET_DHCP_NANOSECONDS_PER_SECOND)

// The largest value of the secs field.
#define __MAX_SECONDS 0xFFFF

static const uint8_t g_limitedBroadcast[NET_IPV4_SIZE] = { 255, 255, 255, 255 };

// The bytes of an IPv4 address for a log message.
#define __IPV4_FORMAT        "%u.%u.%u.%u"
#define __IPV4_ARGS(address) (address)->Bytes[0], (address)->Bytes[1], (address)->Bytes[2], (address)->Bytes[3]

// Returns a random time of 0 to maximum milliseconds, in nanoseconds.
static uint64_t
__RandomMilliseconds(
    _In_ NetDhcpClient_t* client,
    _In_ uint32_t         maximum)
{
    uint32_t value = client->Callbacks.Random(client->Callbacks.Context);

    return (uint64_t)(value % (maximum + 1)) * __NANOSECONDS_PER_MILLISECOND;
}

/**
 * Timers.
 */

// Cancels the client's timer, if one is pending.
static void
__StopTimer(
    _InOut_ NetDhcpClient_t* client)
{
    client->Callbacks.StopTimer(client->Callbacks.Context);
}

// Schedules the client's timer to fire at deadline. A failure leaves the
// client waiting for the next link event, so it is logged and counted.
static void
__StartTimer(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         deadline)
{
    oserr_t oserr;

    oserr = client->Callbacks.StartTimer(client->Callbacks.Context, deadline);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: starting the DHCP client timer failed: %u", oserr);
        client->Stats->TimerFailures++;
    }
}

// The delay before the next DISCOVER or REQUEST of SELECTING and REQUESTING,
// after client->Sends messages of the state were sent. REBOOTING waits the same.
static uint64_t
__RetransmitDelay(
    _In_ NetDhcpClient_t* client)
{
    uint64_t seconds = __FIRST_RETRANSMIT_SECONDS;
    uint32_t i;

    for (i = 1; i < client->Sends && seconds < __MAX_RETRANSMIT_SECONDS; i++) {
        seconds *= 2;
    }
    if (seconds > __MAX_RETRANSMIT_SECONDS) {
        seconds = __MAX_RETRANSMIT_SECONDS;
    }

    // The delay is at least three seconds, so taking the jitter off first
    // cannot go below zero.
    return seconds * NET_DHCP_NANOSECONDS_PER_SECOND - __JITTER_MILLISECONDS * __NANOSECONDS_PER_MILLISECOND +
           __RandomMilliseconds(client, 2 * __JITTER_MILLISECONDS);
}

// The time of the next REQUEST in RENEWING or REBINDING: half the time left
// until end, at least __MINIMUM_RENEW_WAIT from now, and never after end,
// where the state ends.
static uint64_t
__RenewDeadline(
    _In_ uint64_t now,
    _In_ uint64_t end)
{
    uint64_t wait;

    if (end <= now) {
        return now;
    }
    wait = (end - now) / 2;
    if (wait < __MINIMUM_RENEW_WAIT) {
        wait = __MINIMUM_RENEW_WAIT;
    }
    return wait < end - now ? now + wait : end;
}

// Returns deadline, or the end of the installed lease if that comes first. The
// states that can have an old lease use it, so the lease is removed on time.
static uint64_t
__NoLaterThanLease(
    _In_ const NetDhcpClient_t* client,
    _In_ uint64_t               deadline)
{
    if (NetDhcpClientHasLease(client) && client->Lease.ExpiresAt < deadline) {
        return client->Lease.ExpiresAt;
    }
    return deadline;
}

// Returns the delay before a client starts again after a NAK. client->NakCount
// already counts that NAK.
static uint64_t
__NakDelay(
    _In_ const NetDhcpClient_t* client)
{
    uint64_t seconds = __FIRST_NAK_SECONDS;
    uint32_t i;

    for (i = 1; i < client->NakCount && seconds < __MAX_NAK_SECONDS; i++) {
        seconds *= 2;
    }
    return seconds * NET_DHCP_NANOSECONDS_PER_SECOND;
}

// Schedules T1 of the installed lease, or nothing for an infinite lease.
static void
__ScheduleRenewal(
    _InOut_ NetDhcpClient_t* client)
{
    if (client->Lease.RenewAt == NET_DHCP_TIME_NONE) {
        __StopTimer(client);
        return;
    }
    __StartTimer(client, client->Lease.RenewAt);
}

// Schedules the next step of a client from its state: the next message of a
// state that sends, or T1 for BOUND.
static void
__ScheduleNext(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now)
{
    switch (client->State) {
        case NET_DHCP_STATE_SELECTING:
        case NET_DHCP_STATE_REQUESTING:
        case NET_DHCP_STATE_REBOOTING:
            __StartTimer(client, __NoLaterThanLease(client, now + __RetransmitDelay(client)));
            break;
        case NET_DHCP_STATE_BOUND:
            __ScheduleRenewal(client);
            break;
        case NET_DHCP_STATE_RENEWING:
            __StartTimer(client, __RenewDeadline(now, client->Lease.RebindAt));
            break;
        case NET_DHCP_STATE_REBINDING:
            __StartTimer(client, __RenewDeadline(now, client->Lease.ExpiresAt));
            break;
        default:
            ERROR("NET-DHCP: client has no next step in state %u", client->State);
            break;
    }
}

/**
 * Sending.
 */

// Fills in what the message of a client's state carries, and where it goes.
// Returns OS_EOK, or OS_EINVALPARAMS for a state that sends nothing.
static oserr_t
__MakeMessage(
    _In_  const NetDhcpClient_t* client,
    _Out_ NetDhcpOutgoing_t*     messageOut,
    _Out_ NetAddress_t*          destinationOut)
{
    NetAddressFromIpv4(g_limitedBroadcast, destinationOut);
    switch (client->State) {
        case NET_DHCP_STATE_SELECTING:
            messageOut->Type = NET_DHCP_MESSAGE_DISCOVER;
            messageOut->ReplyMode = NET_DHCP_REPLY_BROADCAST;
            return OS_EOK;
        case NET_DHCP_STATE_REQUESTING:
            messageOut->Type = NET_DHCP_MESSAGE_REQUEST;
            messageOut->ReplyMode = NET_DHCP_REPLY_BROADCAST;
            messageOut->RequestedAddress = client->OfferedAddress;
            messageOut->Server = client->OfferServer;
            return OS_EOK;
        case NET_DHCP_STATE_RENEWING:
            // The client has its address now, so the server can answer it
            // directly.
            messageOut->Type = NET_DHCP_MESSAGE_REQUEST;
            messageOut->ClientAddress = client->Lease.Address;
            *destinationOut = client->Lease.Server;
            return OS_EOK;
        case NET_DHCP_STATE_REBINDING:
            messageOut->Type = NET_DHCP_MESSAGE_REQUEST;
            messageOut->ClientAddress = client->Lease.Address;
            return OS_EOK;
        case NET_DHCP_STATE_REBOOTING:
            // The address may be wrong on this link, so it goes into option 50
            // and not into ciaddr. No server is named, so each server of the
            // link may answer (RFC 2131 section 4.3.2).
            messageOut->Type = NET_DHCP_MESSAGE_REQUEST;
            messageOut->ReplyMode = NET_DHCP_REPLY_BROADCAST;
            messageOut->RequestedAddress = client->Lease.Address;
            return OS_EOK;
        default:
            return OS_EINVALPARAMS;
    }
}

// Sends the message of a client's state, and counts it in client->Sends
// whether it could be sent or not, so the delays grow the same way. A message
// that cannot be sent is counted, and the timer of the state sends it again.
static void
__Send(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now)
{
    NetDhcpOutgoing_t message;
    NetAddress_t      destination;
    uint8_t           buffer[NET_DHCP_MESSAGE_SIZE];
    uint64_t          seconds;
    uint32_t          length;
    oserr_t           oserr;

    client->Sends++;

    memset(&message, 0, sizeof(message));
    // The link address is read every time, since a new adapter may bring
    // another one.
    oserr = client->Callbacks.GetLinkAddress(client->Callbacks.Context, message.LinkAddress);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: reading the link address of an interface failed: %u", oserr);
        client->Stats->SendsRefused++;
        return;
    }

    oserr = __MakeMessage(client, &message, &destination);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: client sends nothing in state %u", client->State);
        return;
    }
    seconds = (now - client->ExchangeStart) / NET_DHCP_NANOSECONDS_PER_SECOND;
    message.Seconds = (uint16_t)(seconds > __MAX_SECONDS ? __MAX_SECONDS : seconds);
    message.TransactionId = client->TransactionId;

    oserr = NetDhcpWriteMessage(&message, buffer, sizeof(buffer), &length);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: writing a message failed: %u", oserr);
        client->Stats->SendsRefused++;
        return;
    }

    oserr = client->Callbacks.Send(
        client->Callbacks.Context,
        &destination,
        NET_DHCP_SERVER_PORT,
        &message.ClientAddress,
        buffer,
        length,
        now
    );
    if (oserr != OS_EOK) {
        client->Stats->SendsRefused++;
        return;
    }

    if (message.Type == NET_DHCP_MESSAGE_DISCOVER) {
        client->Stats->DiscoversSent++;
    } else {
        client->RequestStart = now;
        client->Stats->RequestsSent++;
    }
}

/**
 * States.
 */

// Begins a new exchange with a new transaction ID. The secs field counts from
// here.
static void
__NewExchange(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now)
{
    client->TransactionId = client->Callbacks.Random(client->Callbacks.Context);
    client->ExchangeStart = now;
}

// Moves a client into a state that sends, sends the first message of the state
// and schedules the next one.
static void
__EnterSendingState(
    _InOut_ NetDhcpClient_t*  client,
    _In_    enum NetDhcpState state,
    _In_    uint64_t          now)
{
    client->State = state;
    client->Sends = 0;
    __Send(client, now);
    __ScheduleNext(client, now);
}

// Ends the exchange of a client and moves it to INIT. If the link is up,
// restarts discovery immediately when delay is zero or after delay otherwise. If
// the link is down, waits for LINK_UP. An installed lease stays installed.
static void
__Restart(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now,
    _In_    uint64_t         delay)
{
    client->State = NET_DHCP_STATE_INIT;
    client->Sends = 0;
    __StopTimer(client);
    if (client->Link != NET_DHCP_LINK_UP) {
        return;
    }
    if (delay != 0) {
        __StartTimer(client, __NoLaterThanLease(client, now + delay));
        return;
    }
    __NewExchange(client, now);
    __EnterSendingState(client, NET_DHCP_STATE_SELECTING, now);
}

// Starts the check of an installed lease after LINK_UP. The first REQUEST goes
// out when the timer fires. The new transaction ID already keeps out replies to
// an exchange from before the link went down.
static void
__StartCheck(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now)
{
    __NewExchange(client, now);
    client->State = NET_DHCP_STATE_REBOOTING;
    client->Sends = 0;
    __StartTimer(client, __NoLaterThanLease(client, now + __CHECK_HOLD));
}

/**
 * Leases.
 */

// Removes the lease of a client and starts again after delay (see __Restart).
static void
__LoseLease(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now,
    _In_    uint64_t         delay)
{
    TRACE("NET-DHCP: lost lease " __IPV4_FORMAT, __IPV4_ARGS(&client->Lease.Address));
    client->Callbacks.RemoveLease(client->Callbacks.Context);
    memset(&client->Lease, 0, sizeof(client->Lease));
    client->Stats->LeasesLost++;
    __Restart(client, now, delay);
}

// Returns true if the new lease keeps the same address, prefix length, and
// router as the installed lease so only lifetimes need updating.
static bool
__KeepsConfiguration(
    _In_ const NetDhcpClient_t* client,
    _In_ const NetDhcpLease_t*  lease)
{
    return NetAddressEquals(&client->Lease.Address, &lease->Address) &&
           client->Lease.PrefixLength == lease->PrefixLength &&
           NetAddressEquals(&client->Lease.Router, &lease->Router);
}

// Applies the lease of an ACK and moves the client to BOUND. A lease that
// keeps the address, prefix and router of the applied one only moves the
// lifetimes of the address. Any other lease replaces the applied one. A lease
// that cannot be applied leaves the interface without one, and the client
// starts again after __FAILURE_DELAY.
static void
__ApplyLease(
    _InOut_ NetDhcpClient_t*      client,
    _In_    const NetDhcpLease_t* lease,
    _In_    uint64_t              now)
{
    oserr_t oserr;

    if (NetDhcpClientHasLease(client) && __KeepsConfiguration(client, lease)) {
        oserr = client->Callbacks.ApplyLease(
            client->Callbacks.Context,
            lease,
            NET_DHCP_LEASE_EXTEND
        );
        if (oserr != OS_EOK) {
            client->Stats->ConfigurationFailures++;
            client->Callbacks.RemoveLease(client->Callbacks.Context);
            memset(&client->Lease, 0, sizeof(client->Lease));
            __Restart(client, now, __FAILURE_DELAY);
            return;
        }
        client->Lease = *lease;
    } else {
        if (NetDhcpClientHasLease(client)) {
            client->Callbacks.RemoveLease(client->Callbacks.Context);
            memset(&client->Lease, 0, sizeof(client->Lease));
        }
        oserr = client->Callbacks.ApplyLease(
            client->Callbacks.Context,
            lease,
            NET_DHCP_LEASE_INSTALL
        );
        if (oserr != OS_EOK) {
            client->Stats->ConfigurationFailures++;
            __Restart(client, now, __FAILURE_DELAY);
            return;
        }
        client->Lease = *lease;
    }

    TRACE("NET-DHCP: applied " __IPV4_FORMAT "/%u from " __IPV4_FORMAT,
          __IPV4_ARGS(&lease->Address), lease->PrefixLength, __IPV4_ARGS(&lease->Server));
    client->Stats->LeasesApplied++;
    client->State = NET_DHCP_STATE_BOUND;
    client->Sends = 0;
    client->NakCount = 0;
    __ScheduleNext(client, now);
}

/**
 * Receiving.
 */

static void
__Drop(
    _InOut_ NetDhcpStats_t*  stats,
    _In_    enum NetDhcpDrop reason)
{
    stats->Dropped[reason]++;
}

// Validates an OFFER in SELECTING and transitions to REQUESTING for that offer.
// The offer must describe a lease that the ACK could give. Otherwise a bad
// server that answers first would keep the client from a good one.
static void
__TakeOffer(
    _InOut_ NetDhcpClient_t*      client,
    _In_    const NetDhcpReply_t* reply,
    _In_    uint64_t              now)
{
    NetDhcpLease_t lease;
    oserr_t        oserr;

    oserr = NetDhcpMakeLease(reply, now, &lease);
    if (oserr != OS_EOK) {
        TRACE("NET-DHCP: ignored an unusable offer: %u", oserr);
        __Drop(client->Stats, NET_DHCP_DROP_UNUSABLE);
        return;
    }
    client->Stats->Accepted++;
    client->OfferedAddress = reply->YourAddress;
    client->OfferServer = reply->Server;
    // The REQUEST keeps the transaction ID of the DISCOVER (RFC 2131 section
    // 4.4.1).
    __EnterSendingState(client, NET_DHCP_STATE_REQUESTING, now);
}

// Takes an ACK in REQUESTING, RENEWING, REBINDING or REBOOTING. The lease counts
// from the last REQUEST that was sent.
static void
__TakeAck(
    _InOut_ NetDhcpClient_t*      client,
    _In_    const NetDhcpReply_t* reply,
    _In_    uint64_t              now)
{
    NetDhcpLease_t lease;
    oserr_t        oserr;

    oserr = NetDhcpMakeLease(reply, client->RequestStart, &lease);
    if (oserr != OS_EOK) {
        TRACE("NET-DHCP: ignored an unusable ACK: %u", oserr);
        __Drop(client->Stats, NET_DHCP_DROP_UNUSABLE);
        return;
    }
    if (reply->SubnetMask.Family == NET_FAMILY_NONE) {
        WARNING("NET-DHCP: the lease of " __IPV4_FORMAT " has no subnet mask, so its class gives the prefix",
                __IPV4_ARGS(&lease.Address));
    }
    client->Stats->Accepted++;
    __ApplyLease(client, &lease, now);
}

// Counts a NAK that the client acts on.
static void
__CountNak(
    _InOut_ NetDhcpClient_t* client)
{
    client->Stats->Accepted++;
    client->Stats->NaksReceived++;
    client->NakCount++;
}

// Acts on a reply that belongs to this client, by its current state.
static void
__TakeReply(
    _InOut_ NetDhcpClient_t*      client,
    _In_    const NetDhcpReply_t* reply,
    _In_    uint64_t              now)
{
    switch (client->State) {
        case NET_DHCP_STATE_SELECTING:
            if (reply->Type != NET_DHCP_MESSAGE_OFFER) {
                break;
            }
            __TakeOffer(client, reply, now);
            return;
        case NET_DHCP_STATE_REQUESTING:
            // Only the server whose offer was taken answers the REQUEST.
            if (reply->Server.Family != NET_FAMILY_NONE && !NetAddressEquals(&reply->Server, &client->OfferServer)) {
                break;
            }
            if (reply->Type == NET_DHCP_MESSAGE_ACK) {
                __TakeAck(client, reply, now);
                return;
            }
            if (reply->Type == NET_DHCP_MESSAGE_NAK) {
                // The server refused its own offer. That says nothing about an
                // old lease, which stays installed.
                TRACE("NET-DHCP: got a NAK for the requested offer");
                __CountNak(client);
                __Restart(client, now, __NakDelay(client));
                return;
            }
            break;
        case NET_DHCP_STATE_RENEWING:
        case NET_DHCP_STATE_REBINDING:
        case NET_DHCP_STATE_REBOOTING:
            if (reply->Type == NET_DHCP_MESSAGE_ACK) {
                __TakeAck(client, reply, now);
                return;
            }
            if (reply->Type == NET_DHCP_MESSAGE_NAK) {
                __CountNak(client);
                __LoseLease(client, now, __NakDelay(client));
                return;
            }
            break;
        default:
            break;
    }
    __Drop(client->Stats, NET_DHCP_DROP_UNEXPECTED);
}

// Checks that a reply matches this client: it comes from the server port and
// carries the transaction ID of the exchange and the link address of the
// interface.
static bool
__MatchesReply(
    _In_ NetDhcpClient_t*      client,
    _In_ const NetDhcpReply_t* reply,
    _In_ uint16_t              sourcePort)
{
    uint8_t mac[NET_MAC_SIZE];
    oserr_t oserr;

    if (sourcePort != NET_DHCP_SERVER_PORT || reply->TransactionId != client->TransactionId) {
        return false;
    }
    oserr = client->Callbacks.GetLinkAddress(client->Callbacks.Context, mac);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: reading the link address for reply matching failed: %u", oserr);
        return false;
    }
    return memcmp(reply->LinkAddress, mac, NET_MAC_SIZE) == 0;
}

/**
 * Public entry points.
 */

oserr_t
NetDhcpClientInit(
    _Out_ NetDhcpClient_t*                client,
    _In_  const NetDhcpClientCallbacks_t* callbacks,
    _In_  NetDhcpStats_t*                 stats)
{
    if (client == NULL || callbacks == NULL || stats == NULL ||
        callbacks->Send == NULL || callbacks->StartTimer == NULL ||
        callbacks->StopTimer == NULL || callbacks->ApplyLease == NULL ||
        callbacks->RemoveLease == NULL || callbacks->Random == NULL ||
        callbacks->GetLinkAddress == NULL) {
        return OS_EINVALPARAMS;
    }

    memset(client, 0, sizeof(*client));
    client->Callbacks = *callbacks;
    client->Stats = stats;
    client->Link = NET_DHCP_LINK_DOWN;
    client->State = NET_DHCP_STATE_INIT;
    return OS_EOK;
}

void
NetDhcpClientStop(
    _InOut_ NetDhcpClient_t* client)
{
    if (client == NULL || client->State == NET_DHCP_STATE_NONE) {
        return;
    }
    __StopTimer(client);
    memset(client, 0, sizeof(*client));
}

void
NetDhcpClientOnLinkUp(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now)
{
    if (client == NULL || client->State == NET_DHCP_STATE_NONE) {
        return;
    }
    client->Link = NET_DHCP_LINK_UP;
    if (NetDhcpClientHasLease(client)) {
        __StartCheck(client, now);
        return;
    }
    if (client->State == NET_DHCP_STATE_INIT) {
        __StartTimer(client, now + __RandomMilliseconds(client, __START_DELAY_MILLISECONDS));
    }
}

void
NetDhcpClientOnLinkDown(
    _InOut_ NetDhcpClient_t* client)
{
    if (client == NULL || client->State == NET_DHCP_STATE_NONE) {
        return;
    }
    client->Link = NET_DHCP_LINK_DOWN;
    if (client->State == NET_DHCP_STATE_BOUND || client->State == NET_DHCP_STATE_RENEWING ||
        client->State == NET_DHCP_STATE_REBINDING) {
        return;
    }
    client->Sends = 0;
    if (NetDhcpClientHasLease(client)) {
        // The check or the search for a new lease ends here. BOUND lets the
        // lease run on to its end, and the next LINK_UP checks it again.
        client->State = NET_DHCP_STATE_BOUND;
        __ScheduleRenewal(client);
        return;
    }
    client->State = NET_DHCP_STATE_INIT;
    __StopTimer(client);
}

void
NetDhcpClientOnTimer(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now)
{
    if (client == NULL || client->State == NET_DHCP_STATE_NONE) {
        return;
    }
    if (NetDhcpClientHasLease(client) && now >= client->Lease.ExpiresAt) {
        __LoseLease(client, now, 0);
        return;
    }

    switch (client->State) {
        case NET_DHCP_STATE_INIT:
            if (client->Link == NET_DHCP_LINK_UP) {
                __NewExchange(client, now);
                __EnterSendingState(client, NET_DHCP_STATE_SELECTING, now);
            }
            break;
        case NET_DHCP_STATE_SELECTING:
            // DISCOVER goes out again until an OFFER comes.
            __Send(client, now);
            __ScheduleNext(client, now);
            break;
        case NET_DHCP_STATE_REQUESTING:
            if (client->Sends >= __REQUEST_ATTEMPTS) {
                TRACE("NET-DHCP: got no answer to REQUEST, restarting discovery");
                __Restart(client, now, 0);
                break;
            }
            __Send(client, now);
            __ScheduleNext(client, now);
            break;
        case NET_DHCP_STATE_BOUND:
            __NewExchange(client, now);
            __EnterSendingState(client, NET_DHCP_STATE_RENEWING, now);
            break;
        case NET_DHCP_STATE_RENEWING:
            if (now >= client->Lease.RebindAt) {
                __NewExchange(client, now);
                __EnterSendingState(client, NET_DHCP_STATE_REBINDING, now);
                break;
            }
            __Send(client, now);
            __ScheduleNext(client, now);
            break;
        case NET_DHCP_STATE_REBINDING:
            __Send(client, now);
            __ScheduleNext(client, now);
            break;
        case NET_DHCP_STATE_REBOOTING:
            if (client->Sends >= __CHECK_ATTEMPTS) {
                // The old lease stays installed until a new one replaces it.
                TRACE("NET-DHCP: got no answer to the check of a lease, restarting discovery");
                __Restart(client, now, 0);
                break;
            }
            __Send(client, now);
            __ScheduleNext(client, now);
            break;
        default:
            ERROR("NET-DHCP: timer fired in state %u", client->State);
            break;
    }
}

void
NetDhcpClientOnReply(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now,
    _In_    uint16_t         sourcePort,
    _In_    const uint8_t*   data,
    _In_    uint32_t         length)
{
    NetDhcpReply_t reply;
    oserr_t        oserr;

    if (client == NULL || client->State == NET_DHCP_STATE_NONE) {
        return;
    }

    client->Stats->Received++;
    oserr = NetDhcpReadReply(data, length, &reply);
    if (oserr != OS_EOK) {
        __Drop(client->Stats, NET_DHCP_DROP_MALFORMED);
        return;
    }
    if (!__MatchesReply(client, &reply, sourcePort)) {
        __Drop(client->Stats, NET_DHCP_DROP_NOT_OURS);
        return;
    }
    __TakeReply(client, &reply, now);
}

void
NetDhcpClientDropUnmatched(
    _InOut_ NetDhcpStats_t* stats,
    _In_    const uint8_t*  data,
    _In_    uint32_t        length)
{
    NetDhcpReply_t reply;
    oserr_t        oserr;

    if (stats == NULL) {
        return;
    }

    stats->Received++;
    oserr = NetDhcpReadReply(data, length, &reply);
    if (oserr != OS_EOK) {
        __Drop(stats, NET_DHCP_DROP_MALFORMED);
        return;
    }
    __Drop(stats, NET_DHCP_DROP_NOT_OURS);
}

bool
NetDhcpClientHasLease(
    _In_ const NetDhcpClient_t* client)
{
    if (client == NULL) {
        return false;
    }
    return client->Lease.Address.Family != NET_FAMILY_NONE;
}

void
NetDhcpClientGetInfo(
    _In_  const NetDhcpClient_t*  client,
    _Out_ NetDhcpInterfaceInfo_t* infoOut)
{
    if (client == NULL || infoOut == NULL) {
        return;
    }
    memset(infoOut, 0, sizeof(*infoOut));
    infoOut->State = client->State;
    if (NetDhcpClientHasLease(client)) {
        infoOut->Lease = client->Lease;
    }
}
