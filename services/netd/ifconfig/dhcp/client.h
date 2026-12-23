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
 * Pure DHCPv4 client core (RFC 2131, RFC 2132).
 *
 * One NetDhcpClient_t runs the lease state machine for one interface. It takes
 * received reply bytes, link changes and monotonic timestamps in nanoseconds,
 * and calls out through NetDhcpClientCallbacks_t to send datagrams, schedule
 * its one timer, read the link address and install or remove a lease.
 *
 * This core includes only the plain address and link definitions of
 * stack/types and nothing else of netd, so host tests can drive it directly
 * without a packet stack, tables or UDP sockets.
 */

#ifndef __NETD_DHCP_CLIENT_H__
#define __NETD_DHCP_CLIENT_H__

#include "../../stack/base/types/linkdefs.h"
#include "../../stack/base/types/netaddr.h"

// The UDP ports of DHCP (RFC 2131 section 4.1).
#define NET_DHCP_SERVER_PORT 67
#define NET_DHCP_CLIENT_PORT 68

// The most DNS servers (option 6) that a lease keeps.
#define NET_DHCP_MAX_DNS_SERVERS 3

// Every message the client sends has 300 bytes, the smallest BOOTP message
// that relay agents must take (RFC 1542 section 2.1).
#define NET_DHCP_MESSAGE_SIZE 300

// Means "no deadline" or "infinite lease". Matches NET_TIME_NONE.
#define NET_DHCP_TIME_NONE UINT64_MAX

/**
 * @brief DHCPv4 client state for one interface (RFC 2131 section 4.4).
 */
enum NetDhcpState {
    // The client is not running for an interface.
    NET_DHCP_STATE_NONE = 0,
    // The client sends nothing. It waits for the link, or for the delay before
    // the next DISCOVER.
    NET_DHCP_STATE_INIT,
    // DISCOVER was sent, and the client waits for an OFFER.
    NET_DHCP_STATE_SELECTING,
    // REQUEST was sent for an offer, and the client waits for an ACK.
    NET_DHCP_STATE_REQUESTING,
    // The interface has its lease, until T1.
    NET_DHCP_STATE_BOUND,
    // After T1: REQUEST unicast to the server of the lease, until T2.
    NET_DHCP_STATE_RENEWING,
    // After T2: REQUEST broadcast to any server, until the lease ends.
    NET_DHCP_STATE_REBINDING,
    // The link came up while the interface had a lease. REQUEST is broadcast
    // to ask if the address is still right on this link (INIT-REBOOT in RFC
    // 2131 section 3.2). The lease stays installed meanwhile.
    NET_DHCP_STATE_REBOOTING
};

/**
 * @brief Last reported carrier state of an interface. NET_DHCP_LINK_UP means
 * the adapter is running with carrier.
 */
enum NetDhcpLink {
    NET_DHCP_LINK_DOWN = 0,
    NET_DHCP_LINK_UP
};

/**
 * @brief Tells ApplyLease whether a lease replaces the interface configuration
 * or only extends the lifetimes of the lease already installed.
 */
enum NetDhcpLeaseAction {
    // No lease is currently installed; add the address and routes.
    NET_DHCP_LEASE_INSTALL = 0,
    // The address, prefix length and router match the installed lease; update
    // only the lifetimes of the address entry.
    NET_DHCP_LEASE_EXTEND
};

/**
 * @brief A lease as it is applied to an interface. The times are absolute
 * monotonic nanoseconds, or NET_DHCP_TIME_NONE for an infinite lease.
 */
typedef struct NetDhcpLease {
    NetAddress_t Address;
    uint8_t      PrefixLength;
    // The server identifier (option 54), which RENEWING sends to.
    NetAddress_t Server;
    // The first router of option 3, the next hop of the default route. Its
    // family is NET_FAMILY_NONE when the server named no router, and the
    // interface then has no default route.
    NetAddress_t Router;
    // The router that the server named, if it is no address a host can have.
    // The lease is then taken without a router. The family is NET_FAMILY_NONE
    // in every other case.
    NetAddress_t IgnoredRouter;
    NetAddress_t DnsServers[NET_DHCP_MAX_DNS_SERVERS];
    uint32_t     DnsServerCount;
    uint64_t     RenewAt;
    uint64_t     RebindAt;
    uint64_t     ExpiresAt;
} NetDhcpLease_t;

/**
 * @brief What the client knows about one interface. Lease is the installed
 * lease, and zero if there is none. The states BOUND, RENEWING, REBINDING and
 * REBOOTING always have one. INIT, SELECTING and REQUESTING can still have the
 * old lease after a check that no server answered.
 */
typedef struct NetDhcpInterfaceInfo {
    enum NetDhcpState State;
    NetDhcpLease_t    Lease;
} NetDhcpInterfaceInfo_t;

/**
 * @brief Why a received message was dropped. Each dropped message is counted
 * for exactly one reason.
 */
enum NetDhcpDrop {
    // Not a DHCP reply: too short, a wrong op, htype, hlen or magic cookie, an
    // option that runs past the end, no end option or no message type. A
    // message type, server, subnet mask or lease time option of a wrong size
    // also counts here.
    NET_DHCP_DROP_MALFORMED = 0,
    // Not for this client: the interface runs no client, or the source port,
    // the transaction ID or the link address (chaddr) is not the one of the
    // client.
    NET_DHCP_DROP_NOT_OURS,
    // Message type invalid for the current state (such as an OFFER outside
    // SELECTING) or a reply in REQUESTING from a different server than the
    // selected offer.
    NET_DHCP_DROP_UNEXPECTED,
    // An OFFER or ACK with unusable fields: missing server identifier,
    // non-unicast offered address, missing lease time, or an all-zero
    // (0.0.0.0) or non-contiguous subnet mask.
    NET_DHCP_DROP_UNUSABLE,
    // The stack failed to read a message that it holds. This is a fault of
    // the stack itself and is logged as an error.
    NET_DHCP_DROP_INTERNAL,
    // The received UDP payload was larger than the reply copy buffer.
    NET_DHCP_DROP_TOO_LONG,
    NET_DHCP_DROP_COUNT
};

/**
 * @brief Counters shared across interfaces. Received counts every datagram
 * that reached the client, and equals Accepted plus the sum of Dropped.
 */
typedef struct NetDhcpStats {
    uint64_t Received;
    uint64_t Accepted;
    uint64_t Dropped[NET_DHCP_DROP_COUNT];
    uint64_t DiscoversSent;
    uint64_t RequestsSent;
    // Messages that UDP refused, and messages that UDP took but whose frame
    // the adapter reported as failed.
    uint64_t SendsRefused;
    uint64_t SendsFailed;
    // Leases that were applied or extended, and leases that were lost to a
    // NAK or to their end.
    uint64_t LeasesApplied;
    uint64_t LeasesLost;
    uint64_t NaksReceived;
    // Leases that could not be applied to the tables, and timers that could
    // not be scheduled. Both are logged.
    uint64_t ConfigurationFailures;
    uint64_t TimerFailures;
} NetDhcpStats_t;

/**
 * @brief What the client core calls on its connecting layer. Every function
 * pointer is required.
 */
typedef struct NetDhcpClientCallbacks {
    void*    Context;
    // Sends a DHCP message to destination:destinationPort pinned to this
    // interface. clientAddress is the ciaddr field of the message, with the
    // family NET_FAMILY_NONE if that field is zero. The message must then leave
    // from 0.0.0.0, also if a lease is installed (RFC 2131 section 4.1).
    // Otherwise it leaves from clientAddress, the address of the installed
    // lease. Returns OS_EOK if accepted, or an error counted in SendsRefused.
    oserr_t  (*Send)(
        _In_ void*               context,
        _In_ const NetAddress_t* destination,
        _In_ uint16_t            destinationPort,
        _In_ const NetAddress_t* clientAddress,
        _In_ const uint8_t*      data,
        _In_ uint32_t            length,
        _In_ uint64_t            now);
    // Schedules the client's single timer to fire at deadline, replacing any
    // pending timer. Returns OS_EOK, or an error counted in TimerFailures.
    oserr_t  (*StartTimer)(
        _In_ void*    context,
        _In_ uint64_t deadline);
    // Cancels the client's pending timer, if any.
    void     (*StopTimer)(
        _In_ void* context);
    // Installs a new lease or extends the lifetimes of the current lease,
    // depending on action. On failure of NET_DHCP_LEASE_INSTALL, nothing is
    // left installed. On failure of NET_DHCP_LEASE_EXTEND, the core follows up
    // with RemoveLease.
    oserr_t  (*ApplyLease)(
        _In_ void*                   context,
        _In_ const NetDhcpLease_t*   lease,
        _In_ enum NetDhcpLeaseAction action);
    // Removes the currently installed lease.
    void     (*RemoveLease)(
        _In_ void* context);
    // Draws a 32-bit random value for transaction IDs and timer delays.
    uint32_t (*Random)(
        _In_ void* context);
    // Reads the current Ethernet link address (MAC) of the interface.
    oserr_t  (*GetLinkAddress)(
        _In_  void*   context,
        _Out_ uint8_t macOut[NET_MAC_SIZE]);
} NetDhcpClientCallbacks_t;

/**
 * @brief Complete state of one DHCPv4 client core. Owned by the caller so no
 * per-interface heap allocation is required.
 */
typedef struct NetDhcpClient {
    NetDhcpClientCallbacks_t Callbacks;
    NetDhcpStats_t*          Stats;
    enum NetDhcpState        State;
    enum NetDhcpLink         Link;
    // The transaction ID of the exchange, and the time it began, for secs.
    uint32_t                 TransactionId;
    uint64_t                 ExchangeStart;
    // The messages sent in this state, for the retransmission delay and the
    // limits of REQUESTING and REBOOTING.
    uint32_t                 Sends;
    // The NAKs since the last lease was applied, for the restart delay.
    uint32_t                 NakCount;
    // When the last REQUEST was sent. The lease of an ACK counts from here
    // (RFC 2131 section 4.4.1).
    uint64_t                 RequestStart;
    // The offer that REQUESTING asks for.
    NetAddress_t             OfferedAddress;
    NetAddress_t             OfferServer;
    // The installed lease. It is all zero if there is none, so the family of
    // its address tells if the client has a lease.
    NetDhcpLease_t           Lease;
} NetDhcpClient_t;

/**
 * @brief Initializes a client core in NET_DHCP_STATE_INIT with link down.
 *
 * @param client    Caller-owned client state to initialize.
 * @param callbacks Required callback table; copied by value.
 * @param stats     Shared counters updated by the client.
 * @return OS_EOK, or OS_EINVALPARAMS for a missing argument or callback.
 */
__EXTERN oserr_t
NetDhcpClientInit(
    _Out_ NetDhcpClient_t*                client,
    _In_  const NetDhcpClientCallbacks_t* callbacks,
    _In_  NetDhcpStats_t*                 stats);

/**
 * @brief Stops a client core, cancels its timer and clears its state to
 * NET_DHCP_STATE_NONE. Does not call RemoveLease; use when the interface has
 * already been removed from the stack.
 */
__EXTERN void
NetDhcpClientStop(
    _InOut_ NetDhcpClient_t* client);

/**
 * @brief Reports that the interface link came up. Without a lease, INIT
 * schedules the start delay before sending DISCOVER. With a lease, the client
 * asks the servers of the link if the address is still right (REBOOTING), since
 * the interface may be on another network now. The lease stays installed until
 * a server refuses or replaces it, or until it ends.
 */
__EXTERN void
NetDhcpClientOnLinkUp(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now);

/**
 * @brief Reports that the interface link went down or detached. Stops a
 * discovery, a request or a check that is in progress. An installed lease is
 * kept until it ends.
 */
__EXTERN void
NetDhcpClientOnLinkDown(
    _InOut_ NetDhcpClient_t* client);

/**
 * @brief Advances the client when its scheduled timer expires.
 */
__EXTERN void
NetDhcpClientOnTimer(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now);

/**
 * @brief Processes one received UDP payload on port 68 for this client.
 * Updates Received and either Accepted or one Dropped counter.
 */
__EXTERN void
NetDhcpClientOnReply(
    _InOut_ NetDhcpClient_t* client,
    _In_    uint64_t         now,
    _In_    uint16_t         sourcePort,
    _In_    const uint8_t*   data,
    _In_    uint32_t         length);

/**
 * @brief Classifies and counts a UDP payload received on port 68 for an
 * interface that runs no client: MALFORMED if unreadable, NOT_OURS otherwise.
 */
__EXTERN void
NetDhcpClientDropUnmatched(
    _InOut_ NetDhcpStats_t* stats,
    _In_    const uint8_t*  data,
    _In_    uint32_t        length);

/**
 * @brief Returns true if the client has an installed lease, in any state (see
 * NetDhcpInterfaceInfo_t).
 */
__EXTERN bool
NetDhcpClientHasLease(
    _In_ const NetDhcpClient_t* client);

/**
 * @brief Copies the current state and installed lease (if any) of the client.
 */
__EXTERN void
NetDhcpClientGetInfo(
    _In_  const NetDhcpClient_t*  client,
    _Out_ NetDhcpInterfaceInfo_t* infoOut);

#endif //!__NETD_DHCP_CLIENT_H__
