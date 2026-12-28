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
 * Private records and functions of the adapter registry: the registry entry
 * of one port and the functions the registry files share.
 * Only the registry files below include this header. It is not a public API,
 * and the session core uses session-private.h instead.
 *
 * The source files of the registry:
 *
 *   registry.c        the table of ports, the hooks and their replay, the
 *                     entry lookups, attaching a driver, the entry states,
 *                     discovery and removal of devices, the upkeep of ports,
 *                     the messages of the drivers, the end of a pass, the next
 *                     deadline and NetworkAdapterRegistryInitialize
 *   registry-calls.c  the public calls that act on the session of one port:
 *                     the TX and RX packet calls, snapshot, start, stop
 *                     and close
 *   client.c          creating and destroying the Gracht client of a port,
 *                     and the handlers of the events the driver sends
 *   transport.c       the transport of one port: reading one message of the
 *                     driver and sending the next requests
 *
 * The registry has no thread of its own and takes no lock. Everything below runs
 * on the stack worker, which these files call the worker. The only other caller is
 * the thread that starts the runtime, before the worker exists (see registry.h).
 *
 * Each port creates its own Gracht IPC client. Knowing which client received
 * a message tells us which local port session it belongs to, while verifying
 * that the remote peer can be trusted is left to libgracht.
 */

#ifndef __NETD_ADAPTER_REGISTRY_PRIVATE_H__
#define __NETD_ADAPTER_REGISTRY_PRIVATE_H__

#include "registry.h"
#include "../session/session-private.h"
#include <gracht/link/vali.h>

// The most requests one port sends at the end of a pass. The rest follows at the
// end of the next pass, which starts without a sleep.
#define NET_ADAPTER_REQUEST_BUDGET 16

// Longest time in milliseconds between two visits of a port with a session. It
// is a safety net for a call that changed a session and did not mark the port.
#define NET_ADAPTER_VISIT_MILLISECONDS 1000

// Delay in milliseconds before retrying attachment to a discovered device.
#define NET_ADAPTER_ATTACH_RETRY_MILLISECONDS 1000

// Delay in milliseconds before a new session is opened for a port whose session
// failed. The first failure waits the minimum. Each further failure doubles the
// delay, up to the maximum.
#define NET_ADAPTER_REATTACH_MIN_MILLISECONDS 1000
#define NET_ADAPTER_REATTACH_MAX_MILLISECONDS 30000

// How long in milliseconds a session must be RUNNING without a break before the
// next failure of the port waits the minimum delay again.
#define NET_ADAPTER_REATTACH_RESET_MILLISECONDS 60000

/**
 * @brief Where a registry entry is in its life. Adapter is set in the three
 * states that have a session (ATTACHED, CLOSING and REMOVING) and is null in
 * the others.
 *
 * A new port goes from FREE to WAITING_FOR_DRIVER and then to ATTACHED. A
 * session that is closed goes to CLOSING, and once the close has finished the
 * entry goes to WAITING_FOR_DRIVER if a replacement driver waits, or else to
 * CLOSED. A port that is gone goes to REMOVING, and once the close has
 * finished to WAITING_FOR_DRIVER if a driver was announced in the meantime, or
 * else to FREE.
 *
 * A session can also end by itself, when the driver reports a fault or the
 * session core fails the session. The ATTACHED entry then takes the path of a
 * replaced driver, with its own driver as the one that waits. If the driver
 * says that it has no such device, the entry goes to REMOVING instead.
 */
enum AdapterEntryState {
    // The slot describes no port and can be given to a new one.
    ADAPTER_ENTRY_FREE = 0,
    // A driver was announced for the port (PendingDriver). The worker attaches
    // it on its next pass, or once AttachAfter is reached. That is the retry
    // delay if attaching failed, or the reattach delay if a session failed.
    // InstanceId is zero for a new port. When the driver replaces an earlier
    // one, InstanceId is still the instance of the session that was closed.
    ADAPTER_ENTRY_WAITING_FOR_DRIVER,
    // A driver is attached and its session is in use.
    ADAPTER_ENTRY_ATTACHED,
    // The session is closing after NetworkAdapterRegistryClose, because another
    // driver takes over the port, or because the session failed and the same
    // driver gets a new one. The entry keeps its instance
    // afterwards, so the consumer can keep what it configured for the port.
    ADAPTER_ENTRY_CLOSING,
    // The port is gone and its session is closing. Its device was removed, a
    // replacement driver has fewer ports, or its driver answered GET_INFO with
    // OS_ENOENT. The consumer was told once through
    // the Removed hook. The entry loses its instance once the close has
    // finished. A later close or driver change leaves the entry in this state.
    ADAPTER_ENTRY_REMOVING,
    // The session was closed and no driver waits. The entry only keeps the
    // device, port and instance, so a later removal of the device can still
    // report the port. The public calls report the port as missing.
    ADAPTER_ENTRY_CLOSED
};

/**
 * @brief Tells if the driver of a port takes the requests that are sent to it. Only
 * used for the log, see __UpdateSendState in transport.c.
 */
enum AdapterSendState {
    // The last send worked, or the session has sent nothing yet. This is zero, so
    // every new session starts here.
    ADAPTER_SEND_WORKING = 0,
    // The last send failed, and the log has a line about it. The ring of the driver
    // is full, or the driver has ended.
    ADAPTER_SEND_FAILING
};

/**
 * @brief One slot in the global port registry managed by registry.c.
 */
struct AdapterEntry {
    enum AdapterEntryState        State;
    NetAdapterSession_t*          Adapter;

    // Instance of the current session, or of the last one while the entry is
    // CLOSED or waits for a driver. Zero before the first session.
    uint64_t                      InstanceId;
    uuid_t                        Device;
    uuid_t                        Driver;
    uint32_t                      Port;
    int                           Endpoint;
    uint64_t                      Serial;

    // Count of Gracht messages sent on this client. Gracht uses 32-bit message
    // IDs that must not wrap while replies may still arrive, so normal traffic
    // closes the session shortly before UINT32_MAX to leave room for shutdown.
    uint32_t                      SentFrames;

    // If sends to the driver work, and how many have failed since they last did.
    enum AdapterSendState         SendState;
    uint32_t                      FailedSends;

    gracht_client_t*              Client;
    struct vali_link_message      Context;
    bool                          AwaitReply;
    uint64_t                      Now;
    uint8_t                       Operation;
    struct ctt_netadapter_session Session;

    // Count of driver events that were dropped because they named another
    // session. Only the first one is logged. It starts again at each attach.
    uint32_t                      DroppedEvents;

    // Count of driver events that were dropped because the port had no session
    // yet. Only the first one is logged, at trace level. It is separate from
    // DroppedEvents, so that these events cannot hide the warning.
    uint32_t                      EarlyEvents;

    // Driver to attach once the entry has no session. Set in
    // WAITING_FOR_DRIVER, and in CLOSING or REMOVING when a driver was
    // announced while the session closes or the session failed. Zero otherwise.
    uuid_t                        PendingDriver;

    // Earliest monotonic time (ms) of the next attach. Set after a failed local
    // attach and after a failed session. Zero when the attach need not wait.
    uint64_t                      AttachAfter;

    // Delay (ms) that followed the last failed session of this driver, or zero
    // if there is none to remember. The next failure waits twice as long. The
    // delay is kept across sessions. It goes back to zero when a session has
    // been RUNNING for NET_ADAPTER_REATTACH_RESET_MILLISECONDS, or when another
    // driver is announced.
    uint64_t                      ReattachDelay;

    // Monotonic time (ms) when the worker saw the session become RUNNING. Only
    // valid while LastState is NET_ADAPTER_RUNNING.
    uint64_t                      RunningSince;

    // Adapter state that the worker saw on its last pass.
    enum NetAdapterState          LastState;

    // Status and speed of the last log line about the link, so that each change
    // is logged once.
    enum ctt_netadapter_link_status LoggedLinkStatus;
    uint64_t                        LoggedLinkSpeed;
};

/**
 * @brief Finds the entry of a port that has a driver. These are the ports
 * that the public calls without an instance can see.
 *
 * @param device Network device UUID.
 * @param port Port index on the device.
 * @return Matching registry entry, or null if the port has no driver.
 */
__EXTERN struct AdapterEntry*
NetworkAdapterRegistryFindPort(
    _In_ uuid_t   device,
    _In_ uint32_t port);

/**
 * @brief Finds the entry of a port whose session has the given instance.
 * Requests meant for an old session therefore never reach a replacement driver
 * on the same device and port.
 *
 * Only an entry with a session is found, so the caller can use its Adapter. A
 * port that waits for a replacement driver still keeps the instance of the
 * closed session, and a CLOSED port keeps it as well, but neither has a
 * session left. Instance zero never matches, because every session gets a
 * nonzero instance.
 *
 * @param device Network device UUID.
 * @param port Port index on the device.
 * @param instance Instance ID of the session.
 * @return Matching registry entry, or null if no session has that instance.
 */
__EXTERN struct AdapterEntry*
NetworkAdapterRegistryFindSession(
    _In_ uuid_t   device,
    _In_ uint32_t port,
    _In_ uint64_t instance);

/**
 * @brief Close a port that still exists: drop a driver that waits to attach
 * and ask the session to close. The entry stays in the registry and keeps the
 * instance of the session, so the consumer can still identify what it
 * configured for the port. No hook is called. A port that was removed before
 * stays removed.
 *
 * @param entry Registry entry of the port to close.
 */
__EXTERN void
NetworkAdapterRegistryClosePort(
    _In_ struct AdapterEntry* entry);

/**
 * @brief Tells if NetworkAdapterRegistryInitialize has finished. Until then
 * the public calls return without doing anything.
 *
 * @return true once the registry is initialized, false before.
 */
__EXTERN bool
NetworkAdapterRegistryIsInitialized(void);

/**
 * @brief Mark a port as changed. The worker visits it at the end of the pass that
 * runs, or of the next one. Every change that can give a session or an entry
 * something to do needs this, because the worker does not look at the other
 * ports.
 *
 * @param entry Registry entry of the port.
 */
__EXTERN void
NetworkAdapterRegistryMarkPort(
    _In_ const struct AdapterEntry* entry);

/** 
 * @brief Create a dedicated Gracht client for one port and add it to the I/O set.
 * The client delivers the events of the netadapter protocol for the port's entry.
 * On success, the caller must later destroy the client with NetAdapterClientDestroy.
 * On failure, all partially created resources are cleaned up.
 *
 * @param eventSet I/O set descriptor that the worker waits on.
 * @param entry The registry entry of the port. Its events are delivered for this
 *              entry as long as entry->Client is the new client.
 * @param clientOut Receives the connected Gracht client on success.
 * @return 0 on success, or a negative errno-style error code on failure.
 */
__EXTERN int
NetAdapterClientCreate(
    _In_  int                  eventSet,
    _In_  struct AdapterEntry* entry,
    _Out_ gracht_client_t**    clientOut);

/** 
 * @brief Remove a port's Gracht client from the I/O set and shut it down.
 * @param eventSet I/O set descriptor where the client was registered.
 * @param client Client to destroy. Ignored if null.
 */
__EXTERN void
NetAdapterClientDestroy(
    _In_ int              eventSet,
    _In_ gracht_client_t* client);

/**
 * @brief Tells if a message of the driver waits in the client of a port. The
 * worker calls this for a port with a session.
 *
 * @param entry Registry entry of the port.
 * @return true if there is a message, or false if there is none or the client
 *         could not be asked.
 */
__EXTERN bool
NetAdapterTransportHasMessage(
    _In_ const struct AdapterEntry* entry);

/**
 * @brief Read one message of the driver and hand it to the session: an event, or
 * the reply to the pending control request. Sends nothing. Never waits for a
 * message.
 *
 * @param entry Registry entry of the port. It must have a session.
 * @param now Current monotonic time in milliseconds.
 */
__EXTERN void
NetAdapterTransportReadMessage(
    _In_ struct AdapterEntry* entry,
    _In_ uint64_t             now);

/**
 * @brief Send the requests that the session has now, at most
 * NET_ADAPTER_REQUEST_BUDGET.
 *
 * @param entry Registry entry of the port. It must have a session.
 * @param now Current monotonic time in milliseconds.
 * @return true if the budget was used up. The session may have more to send.
 */
__EXTERN bool
NetAdapterTransportSendRequests(
    _In_ struct AdapterEntry* entry,
    _In_ uint64_t             now);

#endif //!__NETD_ADAPTER_REGISTRY_PRIVATE_H__
