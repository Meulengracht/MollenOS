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
 * Global adapter registry: the table of ports, the hooks and their replay,
 * attaching drivers, the entry states, device discovery and removal, the
 * messages of the drivers and the end of a pass.
 *
 * The registry has no thread of its own. The stack worker (runtime/worker.c)
 * reads the driver messages as a work source of its pass, one message per item
 * (NetworkAdapterRegistryRunMessage), and calls NetworkAdapterRegistryEndPass
 * after each pass. This file calls it the worker. Public functions here and in
 * registry-calls.c take the registry lock (registry-lock.c), record what the
 * caller wants (like closing a port or queueing a frame), mark the port as changed
 * and wake the worker. The worker runs all adapter logic under that same lock:
 * attaching drivers, reading and sending Gracht IPC, and advancing each port's
 * state machine. Consumer callbacks run with the lock held, so they must never
 * block or call back into NetworkAdapterRegistry*. They run on the worker, and
 * also on the thread of a caller that removes a device, installs hooks or starts
 * a port.
 *
 * Requests go out at the end of the pass only. All frames of a pass therefore
 * leave in as few messages as possible. The end of a pass visits the ports that
 * were marked and the ports whose deadline has come. A session is visited at
 * least once per second, in case a change forgot its mark.
 *
 * The worker takes the lock once for each message and once for each visit, and
 * gives it back before the next. The lock is handed to waiting callers in order,
 * so a caller waits for at most one message or one visit of the worker, plus the
 * callers ahead of it. NET_ADAPTER_REQUEST_BUDGET limits a visit. The wait of
 * callers and the hold time of the visits are measured, see
 * NetworkAdapterRegistryGetLockStats. docs/threading.md has the whole picture.
 *
 * The worker sleeps no longer than until the next deadline of any port
 * (NetworkAdapterRegistryNextDeadline). The clients of the ports are in its event
 * set, so a driver message ends the sleep at once, and so does a caller that
 * wakes it. A public function that leaves work for the worker must therefore
 * mark the port and wake it.
 *
 * See registry-private.h for the internal registry and transport helpers, and
 * for what each file of the registry holds.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <io.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

#include <ctt_netadapter_service_client.h>

#include "registry-private.h"

static struct AdapterEntry           g_adapters[NET_ADAPTER_LIMIT];
static uint64_t                      g_nextInstanceId = 1;
static NetworkAdapterRegistryHooks_t g_hooks;
static bool                          g_initialized;
// The event set and the wake event of the worker. The runtime creates both.
static int                           g_eventSet;
static int                           g_wake;

// The ports that changed since their last visit, with bit i for slot i. A bit is
// changed with the registry lock held. The worker reads the mask without it.
static atomic_uint g_changedPorts;

// The fields below belong to the worker. No other thread uses them.
// The ports with a session, with bit i for slot i. Each has a Gracht client.
static uint32_t g_sessionPorts;
// The time in milliseconds at which each slot is visited next without a mark, as
// __EntryDeadline gave it at the last visit.
static uint64_t g_dueAt[NET_ADAPTER_LIMIT];
// The port whose message is read next, or NET_ADAPTER_LIMIT, and the slot at which
// the search for the one after it starts.
static uint32_t g_messagePort = NET_ADAPTER_LIMIT;
static uint32_t g_nextMessagePort;

_Static_assert(NET_ADAPTER_LIMIT <= 32, "every port needs a bit in the port masks");

bool
NetworkAdapterRegistryIsInitialized(void)
{
    return g_initialized;
}

void
NetworkAdapterRegistryWakeWorker(void)
{
    unsigned int one = 1;
    if (g_initialized) {
        (void)write(g_wake, &one, sizeof(one));
    }
}

void
NetworkAdapterRegistryMarkPortLocked(
    _In_ const struct AdapterEntry* entry)
{
    atomic_fetch_or(&g_changedPorts, 1U << (uint32_t)(entry - g_adapters));
}

// The callbacks below wrap the consumer's global NetworkAdapterRegistryHooks_t
// table, passing its Context and tagging each adapter event with the entry's
// Device, Port, and InstanceId.
static bool
__OnReceivePacket(
    _In_ void*                       context,
    _In_ const NetAdapterRxPacket_t* packet)
{
    struct AdapterEntry* entry = context;
    if (!g_hooks.ReceivePacket) {
        return false;
    }

    return g_hooks.ReceivePacket(
        g_hooks.Context,
        entry->Device,
        entry->Port,
        entry->InstanceId,
        packet
    );
}

static void
__OnTransmitted(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    struct AdapterEntry* entry = context;
    if (g_hooks.Transmitted) {
        g_hooks.Transmitted(g_hooks.Context, entry->Device, entry->Port, entry->InstanceId, cookie, status);
    }
}

/**
 * @brief Log the link of a port when its status or speed differs from the last
 * line. A replay, or a report that repeats the same values, logs nothing.
 */
static void
__LogLinkChange(
    _In_ struct AdapterEntry*              entry,
    _In_ const struct ctt_netadapter_link* link)
{
    const char* status = "unknown";

    if (link->status == entry->LoggedLinkStatus && link->speed_bps == entry->LoggedLinkSpeed) {
        return;
    }
    entry->LoggedLinkStatus = link->status;
    entry->LoggedLinkSpeed = link->speed_bps;

    if (link->status == CTT_NETADAPTER_LINK_STATUS_UP) {
        status = "up";
    } else if (link->status == CTT_NETADAPTER_LINK_STATUS_DOWN) {
        status = "down";
    }

    // Not every driver knows the speed, and a link that is down has none.
    if (link->status == CTT_NETADAPTER_LINK_STATUS_UP && link->speed_bps != 0) {
        DEBUG("netadapter device=%u port=%u link is %s, %llu Mbit/s",
              entry->Device, entry->Port, status, (unsigned long long)(link->speed_bps / 1000000));
    } else {
        DEBUG("netadapter device=%u port=%u link is %s", entry->Device, entry->Port, status);
    }
}

static void
__OnLink(
    _In_ void*                             context,
    _In_ const struct ctt_netadapter_link* link)
{
    struct AdapterEntry* entry = context;

    __LogLinkChange(entry, link);
    if (g_hooks.Link) {
        g_hooks.Link(g_hooks.Context, entry->Device, entry->Port, entry->InstanceId, link);
    }
}

static void
__OnState(
    _In_ void*                     context,
    _In_ const NetAdapterStatus_t* status)
{
    struct AdapterEntry* entry = context;
    if (g_hooks.State) {
        g_hooks.State(
            g_hooks.Context,
            entry->Device,
            entry->Port,
            entry->InstanceId,
            status
        );
    }
}

/**
 * @brief Report through the Removed hook that the port of an entry is gone.
 * The registry calls this directly when it removes a port or replays the
 * hooks.
 */
static void
__OnRemoved(
    _In_ const struct AdapterEntry* entry)
{
    if (g_hooks.Removed) {
        g_hooks.Removed(g_hooks.Context, entry->Device, entry->Port, entry->InstanceId);
    }
}

/**
 * @brief Build the callback table for one adapter entry.
 * Leaves ReceivePacket null if the consumer did not install one. That lets
 * rx.c know when no consumer is listening, so it skips backup copies and
 * counts every received frame as dropped.
 */
static NetAdapterCallbacks_t
__AdapterCallbacks(struct AdapterEntry* entry)
{
    return (NetAdapterCallbacks_t){
        .Transmitted = __OnTransmitted,
        .Link = __OnLink,
        .State = __OnState,
        .Context = entry,
        .ReceivePacket = g_hooks.ReceivePacket ? __OnReceivePacket : NULL
    };
}

/**
 * @brief Tells if a registry slot describes a port. Every state but
 * ADAPTER_ENTRY_FREE does.
 */
static bool
__EntryIsInUse(
    _In_ const struct AdapterEntry* entry)
{
    return entry->State != ADAPTER_ENTRY_FREE;
}

/**
 * @brief Tells if a port has a driver, either one with a session or one that
 * waits to attach. A CLOSED port has none, and the public calls report it as
 * missing.
 */
static bool
__EntryHasDriver(
    _In_ const struct AdapterEntry* entry)
{
    return __EntryIsInUse(entry) && entry->State != ADAPTER_ENTRY_CLOSED;
}

/**
 * @brief Tells if an entry has a session, which means Adapter is set.
 */
static bool
__EntryHasSession(
    _In_ const struct AdapterEntry* entry)
{
    return entry->State == ADAPTER_ENTRY_ATTACHED ||
           entry->State == ADAPTER_ENTRY_CLOSING ||
           entry->State == ADAPTER_ENTRY_REMOVING;
}

/**
 * @brief Tells if the session of an entry is closing, either for a close
 * (CLOSING) or because the port is gone (REMOVING).
 */
static bool
__EntryIsClosing(
    _In_ const struct AdapterEntry* entry)
{
    return entry->State == ADAPTER_ENTRY_CLOSING || entry->State == ADAPTER_ENTRY_REMOVING;
}

/**
 * @brief Finds the entry of a port in any state but free, so also a CLOSED
 * port that only keeps its instance.
 */
static struct AdapterEntry*
__FindEntry(
    _In_ uuid_t   device,
    _In_ uint32_t port)
{
    for (int i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        if (__EntryIsInUse(&g_adapters[i]) &&
            g_adapters[i].Device == device && g_adapters[i].Port == port) {
            return &g_adapters[i];
        }
    }
    return NULL;
}

struct AdapterEntry*
NetworkAdapterRegistryFindPortLocked(
    _In_ uuid_t   device,
    _In_ uint32_t port)
{
    struct AdapterEntry* entry = __FindEntry(device, port);
    return entry && __EntryHasDriver(entry) ? entry : NULL;
}

struct AdapterEntry*
NetworkAdapterRegistryFindSessionLocked(
    _In_ uuid_t   device,
    _In_ uint32_t port,
    _In_ uint64_t instance)
{
    struct AdapterEntry* entry = __FindEntry(device, port);
    if (entry == NULL || !__EntryHasSession(entry) || entry->InstanceId != instance) {
        return NULL;
    }
    return entry;
}

/** 
 * @brief Attach a pending driver to an empty registry slot.
 * Only runs once any prior adapter on that port has finished closing and been
 * freed. On failure, PendingDriver stays set so the worker retries once per
 * second without losing a one-shot device discovery event.
 */
static void
__AttachPendingPort(
    _In_ struct AdapterEntry* entry,
    _In_ uint64_t             now)
{
    NetAdapterSession_t*  adapter;
    NetAdapterConfig_t    config;
    NetAdapterStatus_t    adapterStatus;
    gracht_client_t*      client;
    oserr_t               oserr;
    int                   status;

    // Skip if no driver is waiting, or while waiting out the delay after a
    // failed attach or a failed session.
    if (entry->State != ADAPTER_ENTRY_WAITING_FOR_DRIVER || now < entry->AttachAfter) {
        if (entry->AttachAfter && now < entry->AttachAfter) {
            TRACE("__AttachPendingPort: backoff device=%u port=%u retry_in=%llu ms",
                  entry->Device, entry->Port, entry->AttachAfter - now);
        }
        return;
    }

    // Space attach attempts at least one second apart so a failing driver cannot
    // spin the worker loop. Every return below leaves this time in the entry.
    entry->AttachAfter = now + NET_ADAPTER_ATTACH_RETRY_MILLISECONDS;

    // Stop attaching if 64-bit instance IDs ever reach the limit, since a wrap
    // could make a stale instance ID match a brand-new session.
    if (g_nextInstanceId == UINT64_MAX) {
        ERROR("__AttachPendingPort: adapter instance identities are used up");
        return;
    }

    TRACE("__AttachPendingPort: attempting attach device=%u port=%u driver=%u",
          entry->Device, entry->Port, entry->Driver);
    status = NetAdapterClientCreate(g_eventSet, entry, &client);
    if (status) {
        ERROR("__AttachPendingPort: failed to create NetAdapter client: %i", status);
        return;
    }

    NetAdapterConfigInitializeDefault(&config);
    NetAdapterCallbacks_t callbacks = __AdapterCallbacks(entry);
    oserr = NetAdapterCreate(
        entry->Device,
        entry->PendingDriver,
        entry->Port,
        &config,
        &callbacks,
        &adapter
    );
    if (oserr != OS_EOK) {
        ERROR("__AttachPendingPort: failed to create adapter device=%u port=%u",
              entry->Device, entry->Port);
        NetAdapterClientDestroy(g_eventSet, client);
        return;
    }
    TRACE("__AttachPendingPort: successfully attached device=%u port=%u",
          entry->Device, entry->Port);

    // Update the provided entry with the new adapter and client information.
    *entry = (struct AdapterEntry){
        .State = ADAPTER_ENTRY_ATTACHED,
        .Adapter = adapter,
        .InstanceId = g_nextInstanceId++,
        .Device = entry->Device,
        .Driver = entry->PendingDriver,
        .Port = entry->Port,
        .Endpoint = gracht_client_iod(client),
        .Client = client,
        .ReattachDelay = entry->ReattachDelay
    };
    g_sessionPorts |= 1U << (uint32_t)(entry - g_adapters);

    // Publish the new identity before a removal or GET_INFO response can arrive.
    NetAdapterGetStatus(adapter, &adapterStatus);
    __OnState(entry, &adapterStatus);
}

/**
 * @brief Set the driver that attaches to a port once it has no session. A
 * CLOSED port goes back to waiting for a driver. In any other state the entry
 * keeps its state, and the driver replaces one that was announced before.
 *
 * The delays belong to the driver that failed. Another driver does not wait for
 * them. An announcement that repeats the waiting driver keeps them.
 */
static void
__SetPendingDriver(
    _In_ struct AdapterEntry* entry,
    _In_ uuid_t               driver)
{
    if (entry->PendingDriver != driver) {
        entry->AttachAfter = 0;
        entry->ReattachDelay = 0;
    }
    entry->PendingDriver = driver;
    if (entry->State == ADAPTER_ENTRY_CLOSED) {
        entry->State = ADAPTER_ENTRY_WAITING_FOR_DRIVER;
    }
    NetworkAdapterRegistryMarkPortLocked(entry);
}

/**
 * @brief Drop the driver that waits to attach to a port. An entry that only
 * waited for that driver goes to CLOSED if it keeps the instance of an earlier
 * session, or else becomes free.
 */
static void
__DropPendingDriver(
    _In_ struct AdapterEntry* entry)
{
    entry->PendingDriver = UUID_INVALID;
    if (entry->State != ADAPTER_ENTRY_WAITING_FOR_DRIVER) {
        return;
    }

    if (entry->InstanceId) {
        entry->State = ADAPTER_ENTRY_CLOSED;
    } else {
        memset(entry, 0, sizeof(struct AdapterEntry));
    }
}

/**
 * @brief Ask the session of an entry to close, if the entry has one. An
 * ATTACHED entry goes to CLOSING. A CLOSING or REMOVING entry keeps its state,
 * so a removed port stays removed, and the close request is passed on again.
 */
static void
__CloseSession(
    _In_ struct AdapterEntry* entry)
{
    if (!__EntryHasSession(entry)) {
        return;
    }

    if (entry->State == ADAPTER_ENTRY_ATTACHED) {
        entry->State = ADAPTER_ENTRY_CLOSING;
    }
    TRACE("CloseSession: device=%u port=%u instance=%llu state=%u",
          entry->Device, entry->Port, entry->InstanceId, entry->State);
    NetAdapterClose(entry->Adapter);
    NetworkAdapterRegistryMarkPortLocked(entry);
}

void
NetworkAdapterRegistryDiscoverLocked(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint32_t port)
{
    struct AdapterEntry* existing;

    TRACE("NetworkAdapterRegistryDiscoverLocked: device=%u driver=%u port=%u",
          device, driver, port);

    if (!device || !driver || port >= NET_ADAPTER_LIMIT) {
        if (port >= NET_ADAPTER_LIMIT) {
            WARNING("NetworkAdapterRegistryDiscoverLocked: port %u exceeds limit %u",
                    port, NET_ADAPTER_LIMIT);
        }
        return;
    }
    
    existing = __FindEntry(device, port);
    if (existing) {
        // Close and replace an existing entry unless this driver is attached
        // and its session is in use.
        if (existing->State != ADAPTER_ENTRY_ATTACHED || existing->Driver != driver) {
            TRACE("NetworkAdapterRegistryDiscoverLocked: marking existing adapter for replacement device=%u port=%u",
                  device, port);

            __SetPendingDriver(existing, driver);
            __CloseSession(existing);
        }
        return;
    }

    // No existing entry matched. Take the first free registry slot.
    for (int i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        struct AdapterEntry* entry = &g_adapters[i];
        if (!__EntryIsInUse(entry)) {
            TRACE("NetworkAdapterRegistryDiscoverLocked: registered entry slot=%d device=%u port=%u",
                  i, device, port);

            *entry = (struct AdapterEntry){
                .State = ADAPTER_ENTRY_WAITING_FOR_DRIVER,
                .Device = device,
                .Port = port,
                .PendingDriver = driver
            };
            NetworkAdapterRegistryMarkPortLocked(entry);
            return;
        }
    }
    ERROR("NetworkAdapterRegistryDiscoverLocked: no free slots device=%u port=%u", device, port);
}

void
NetworkAdapterRegistryClosePortLocked(
    _In_ struct AdapterEntry* entry)
{
    TRACE("ClosePort: device=%u port=%u instance=%llu state=%u",
          entry->Device, entry->Port, entry->InstanceId, entry->State);
    __DropPendingDriver(entry);
    __CloseSession(entry);
}

/**
 * @brief Remove a port that is gone, because its device was removed, a
 * replacement driver no longer has it, or its driver does not know the device.
 * The port is reported through the Removed hook, and then the entry is given
 * up: at once if it has no session, or else when the session has closed (see
 * __FinishClose).
 *
 * A REMOVING entry keeps its device, port and instance while the session
 * closes, so this function can be called again for the same port, for example
 * when the removal of a device arrives twice. The port is reported only the
 * first time. Every call drops a driver that was announced since.
 *
 * @param entry Registry entry of the port to remove.
 * @param detail Text that ends the log line of the removal. Can be empty.
 */
static void
__RemovePort(
    _In_ struct AdapterEntry* entry,
    _In_ const char*          detail)
{
    TRACE("RemovePort: device=%u port=%u instance=%llu state=%u",
          entry->Device, entry->Port, entry->InstanceId, entry->State);
    if (entry->State != ADAPTER_ENTRY_REMOVING && entry->InstanceId != 0) {
        DEBUG("netadapter device=%u port=%u was removed: instance=%llu%s",
              entry->Device, entry->Port, (unsigned long long)entry->InstanceId, detail);
        __OnRemoved(entry);
    }

    if (!__EntryHasSession(entry)) {
        // No session is left to close, so the slot is free right away.
        memset(entry, 0, sizeof(struct AdapterEntry));
        return;
    }
    entry->State = ADAPTER_ENTRY_REMOVING;
    NetworkAdapterRegistryClosePortLocked(entry);
}

void
NetworkAdapterRegistryRemoveLocked(
    _In_ uuid_t device)
{
    oserr_t oserr;
    TRACE("NetworkAdapterRegistryRemoveLocked: device=%u", device);

    // Clear waiting drivers and close all open ports for this device. A port
    // that is still closing after an earlier removal is not reported again.
    for (int i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        struct AdapterEntry* entry = &g_adapters[i];
        if (!__EntryIsInUse(entry) || entry->Device != device) {
            continue;
        }
        __RemovePort(entry, "");

        // The caller knows that the DMA of the device has stopped, because the
        // driver has ended or the device was removed. After a removal the
        // process of the driver may still run. The session does not have to ask
        // the driver for a close, and __FinishClose destroys it on the next
        // visit. A session that cannot be closed stays QUARANTINED in its
        // REMOVING entry.
        if (__EntryHasSession(entry)) {
            oserr = NetAdapterDriverEnded(entry->Adapter);
            if (oserr != OS_EOK) {
                ERROR("NetworkAdapterRegistryRemoveLocked: closing the session of device=%u port=%u failed: %u",
                      entry->Device, entry->Port, oserr);
            }
        }
    }
}

void
NetworkAdapterRegistryDiscover(
    _In_ uuid_t device,
    _In_ uuid_t driver)
{
    TRACE("NetworkAdapterRegistryDiscover: device=%u driver=%u", device, driver);

    if (!g_initialized || !device || !driver) {
        if (!g_initialized) {
            WARNING("NetworkAdapterRegistryDiscover: not initialized");
        }
        return;
    }
    
    NetworkAdapterRegistryLock();
    // When a driver changes on a device, close any extra ports (port 1+) created
    // by the old driver. Only port 0 starts here, and extra ports get added once
    // the new driver replies to GET_INFO with its port_count.
    for (int i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        struct AdapterEntry* entry = &g_adapters[i];
        if (entry->Device == device && entry->Port &&
            __EntryHasDriver(entry) && entry->Driver != driver) {
            NetworkAdapterRegistryClosePortLocked(entry);
        }
    }
    NetworkAdapterRegistryDiscoverLocked(device, driver, 0);
    NetworkAdapterRegistryUnlock();
    
    NetworkAdapterRegistryWakeWorker();
}

void
NetworkAdapterRegistryRemove(
    _In_ uuid_t device)
{
    TRACE("NetworkAdapterRegistryRemove: device=%u", device);
    
    // Sanitize against uninitialized
    if (!g_initialized) {
        WARNING("NetworkAdapterRegistryRemove: not initialized");
        return;
    }

    NetworkAdapterRegistryLock();
    NetworkAdapterRegistryRemoveLocked(device);
    NetworkAdapterRegistryUnlock();

    // Notify the worker
    NetworkAdapterRegistryWakeWorker();
}

/**
 * @brief Log a change of the adapter state of a port. A port that becomes
 * RUNNING is logged with its instance, MAC address and MTU. A port that becomes
 * QUARANTINED, or FAILED while it closes, is logged as a warning with its last
 * error. __ReattachFailedSession logs the failed session of an ATTACHED entry,
 * because it knows when the reattach is tried.
 */
static void
__LogStateChange(
    _In_ struct AdapterEntry*        entry,
    _In_ const NetAdapterSnapshot_t* snapshot)
{
    const struct ctt_netadapter_mac* mac = &snapshot->Info.current_mac;

    if (snapshot->State == entry->LastState) {
        return;
    }
    entry->LastState = snapshot->State;

    if (snapshot->State == NET_ADAPTER_RUNNING) {
        DEBUG("netadapter device=%u port=%u is running%s: instance=%llu mac=%02x:%02x:%02x:%02x:%02x:%02x mtu=%u",
              entry->Device, entry->Port, entry->ReattachDelay ? " again" : "",
              (unsigned long long)entry->InstanceId,
              mac->octet0, mac->octet1, mac->octet2, mac->octet3, mac->octet4, mac->octet5,
              snapshot->Mtu);
    } else if (snapshot->State == NET_ADAPTER_QUARANTINED ||
               (snapshot->State == NET_ADAPTER_FAILED && __EntryIsClosing(entry))) {
        WARNING("netadapter device=%u port=%u state=%u error=%u",
            entry->Device,
            entry->Port,
            snapshot->State,
            snapshot->LastError
        );
    }
}

/**
 * @brief Forget the reattach delay of a port once its session has been RUNNING
 * for NET_ADAPTER_REATTACH_RESET_MILLISECONDS. Must run before __LogStateChange,
 * because LastState still tells if the session was RUNNING on the last pass.
 */
static void
__UpdateReattachDelay(
    _In_ struct AdapterEntry*        entry,
    _In_ const NetAdapterSnapshot_t* snapshot)
{
    if (snapshot->State != NET_ADAPTER_RUNNING) {
        return;
    }

    if (entry->LastState != NET_ADAPTER_RUNNING) {
        entry->RunningSince = entry->Now;
    } else if (entry->Now >= entry->RunningSince + NET_ADAPTER_REATTACH_RESET_MILLISECONDS) {
        entry->ReattachDelay = 0;
    }
}

/**
 * @brief Prepare a new session for a port whose session ended by itself: the
 * driver reported a fault, or the session core failed the session. The entry is
 * treated like one whose driver was replaced, with its own driver as the one
 * that waits. __FinishClose then releases the session, and __AttachPendingPort
 * opens the next one after the delay.
 *
 * Only an ATTACHED entry is handled. In CLOSING and REMOVING the session was
 * asked to end. A QUARANTINED session is left alone, because the driver may
 * still use its shared memory.
 */
static void
__ReattachFailedSession(
    _In_ struct AdapterEntry*        entry,
    _In_ const NetAdapterSnapshot_t* snapshot)
{
    uint64_t delay;

    if (entry->State != ADAPTER_ENTRY_ATTACHED ||
        (snapshot->State != NET_ADAPTER_CLOSED && snapshot->State != NET_ADAPTER_FAILED)) {
        return;
    }

    delay = entry->ReattachDelay * 2;
    if (delay < NET_ADAPTER_REATTACH_MIN_MILLISECONDS) {
        delay = NET_ADAPTER_REATTACH_MIN_MILLISECONDS;
    } else if (delay > NET_ADAPTER_REATTACH_MAX_MILLISECONDS) {
        delay = NET_ADAPTER_REATTACH_MAX_MILLISECONDS;
    }

    // Setting the driver clears the delays, so they are stored after it.
    __SetPendingDriver(entry, entry->Driver);
    entry->ReattachDelay = delay;
    entry->AttachAfter = entry->Now + delay;
    __CloseSession(entry);

    WARNING("netadapter device=%u port=%u session ended: state=%u error=%u, reattach in %llu ms",
            entry->Device, entry->Port, snapshot->State, snapshot->LastError, (unsigned long long)delay);
}

/**
 * @brief Tells if the driver of a port answered GET_INFO with OS_ENOENT, which
 * means that it has no such device. This happens when the device was removed and
 * deviced could not send an event for it.
 *
 * GET_INFO is the first request of a session. The session is not open yet and
 * has no shared memory, so the port can be removed without a proof that DMA has
 * stopped. The port count stays zero until the driver has answered GET_INFO
 * with success. This tells the answer apart from an OS_ENOENT to a later
 * request. A timeout and a reply that cannot be read have other errors.
 *
 * Port 0 adds every port that its driver lists. A listed port is therefore
 * not reported here. It would be added again on the next pass, without a delay.
 */
static bool
__DriverHasNoDevice(
    _In_ const struct AdapterEntry*  entry,
    _In_ const NetAdapterSnapshot_t* snapshot)
{
    const struct AdapterEntry* firstPort;

    if (entry->State != ADAPTER_ENTRY_ATTACHED || snapshot->State != NET_ADAPTER_FAILED ||
        snapshot->LastError != OS_ENOENT || snapshot->Info.port_count != 0) {
        return false;
    }

    if (entry->Port == 0) {
        return true;
    }
    firstPort = __FindEntry(entry->Device, 0);
    return firstPort == NULL || !__EntryHasSession(firstPort) ||
           firstPort->Adapter->Info.port_count <= entry->Port;
}

/**
 * @brief Add ports 1 to portCount - 1 of a multiport device, with the driver
 * of its port 0. A port that is already in the registry with that driver is
 * left as it is.
 */
static void
__AddPortsOfDevice(
    _In_ const struct AdapterEntry* firstPort,
    _In_ uint32_t                   portCount)
{
    TRACE("AddPortsOfDevice: device=%u port_count=%u", firstPort->Device, portCount);
    for (uint32_t port = 1; port < portCount; ++port) {
        if (port >= NET_ADAPTER_LIMIT) {
            WARNING("AddPortsOfDevice: port %u exceeds NET_ADAPTER_LIMIT", port);
            break;
        }
        NetworkAdapterRegistryDiscoverLocked(firstPort->Device, firstPort->Driver, port);
    }
}

/**
 * @brief Remove the ports of a device numbered portCount and up. A
 * replacement driver can have fewer ports than the driver before it, and the
 * ports it does not have are gone. A port that is already REMOVING is not
 * reported again.
 */
static void
__RemovePortsBeyond(
    _In_ uuid_t   device,
    _In_ uint32_t portCount)
{
    for (int i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        struct AdapterEntry* entry = &g_adapters[i];
        if (__EntryIsInUse(entry) && entry->Device == device && entry->Port >= portCount) {
            __RemovePort(entry, "");
        }
    }
}

/**
 * @brief Destroy the session of a CLOSING or REMOVING entry once the session
 * is CLOSED or FAILED, and move the entry on. A QUARANTINED session never gets
 * here, so its buffers stay allocated and no replacement driver can attach
 * over them until the device is removed.
 *
 * A driver that waits attaches next, so the entry goes to WAITING_FOR_DRIVER.
 * Otherwise a CLOSING entry goes to CLOSED and keeps its instance, and a
 * REMOVING entry becomes free. A REMOVING entry also loses its instance when a
 * driver waits, because that driver attaches to a new port. The delays after a
 * failed session stay in the entry.
 */
static void
__FinishClose(
    _In_ struct AdapterEntry*        entry,
    _In_ const NetAdapterSnapshot_t* snapshot)
{
    enum AdapterEntryState nextState;
    oserr_t                oserr;

    if (!__EntryIsClosing(entry) ||
        (snapshot->State != NET_ADAPTER_CLOSED && snapshot->State != NET_ADAPTER_FAILED)) {
        return;
    }

    // OS_EBUSY is normal while callers still hold RX or TX packets. Returning
    // the last packet marks the port, and the next visit tries again.
    oserr = NetAdapterDestroy(&entry->Adapter);
    if (oserr == OS_EBUSY) {
        return;
    }
    if (oserr != OS_EOK) {
        WARNING("FinishClose: failed to destroy adapter device=%u port=%u: %u",
                entry->Device, entry->Port, oserr);
        return;
    }
    NetAdapterClientDestroy(g_eventSet, entry->Client);
    g_sessionPorts &= ~(1U << (uint32_t)(entry - g_adapters));

    if (entry->PendingDriver) {
        nextState = ADAPTER_ENTRY_WAITING_FOR_DRIVER;
    } else if (entry->State == ADAPTER_ENTRY_CLOSING) {
        nextState = ADAPTER_ENTRY_CLOSED;
    } else {
        nextState = ADAPTER_ENTRY_FREE;
    }
    TRACE("FinishClose: device=%u port=%u instance=%llu state=%u next=%u",
          entry->Device, entry->Port, entry->InstanceId, entry->State, nextState);

    *entry = (struct AdapterEntry){
        .State = nextState,
        .Device = entry->Device,
        .Port = entry->Port,
        .InstanceId = entry->State == ADAPTER_ENTRY_CLOSING ? entry->InstanceId : 0,
        .PendingDriver = entry->PendingDriver,
        .AttachAfter = entry->AttachAfter,
        .ReattachDelay = entry->ReattachDelay
    };
}

/**
 * @brief Run the periodic work of one port that has a session: log a changed
 * adapter state, remove the port if its driver does not know the device, prepare
 * a new session if this one failed, let port 0 add and remove the other ports of
 * its device, and destroy a session that has finished closing. The caller has set
 * entry->Now to the time of the visit.
 */
static void
__UpdatePort(
    _In_ struct AdapterEntry* entry)
{
    NetAdapterSnapshot_t snapshot;

    NetAdapterSnapshot(entry->Adapter, &snapshot);
    __UpdateReattachDelay(entry, &snapshot);
    __LogStateChange(entry, &snapshot);
    if (__DriverHasNoDevice(entry, &snapshot)) {
        __RemovePort(entry, ", its driver has no such device");
    }
    __ReattachFailedSession(entry, &snapshot);

    // The GET_INFO reply of port 0 tells how many ports the device has. Both
    // steps run on every visit and change nothing once the registry matches
    // the count, so a port that found no free slot is added on a later visit.
    if (entry->Port == 0 && !__EntryIsClosing(entry) && snapshot.Info.port_count) {
        __AddPortsOfDevice(entry, snapshot.Info.port_count);
        __RemovePortsBeyond(entry->Device, snapshot.Info.port_count);
    }

    __FinishClose(entry, &snapshot);
}

/**
 * @brief Earliest monotonic time (ms) at which an entry has work without a
 * driver message or a call. Covers each time that this file compares with the
 * time of the pass, and the deadlines of the session. A port with a session is
 * also visited after NET_ADAPTER_VISIT_MILLISECONDS. A time that has passed means
 * there is work now.
 */
static uint64_t
__EntryDeadline(
    _In_ const struct AdapterEntry* entry,
    _In_ uint64_t                   now)
{
    uint64_t deadline;
    uint64_t resetAt;

    if (entry->State == ADAPTER_ENTRY_WAITING_FOR_DRIVER) {
        return entry->AttachAfter;
    }
    if (!__EntryHasSession(entry)) {
        return NET_ADAPTER_DEADLINE_NONE;
    }

    deadline = NetAdapterNextDeadline(entry->Adapter, now);
    if (deadline > now + NET_ADAPTER_VISIT_MILLISECONDS) {
        deadline = now + NET_ADAPTER_VISIT_MILLISECONDS;
    }

    // __UpdateReattachDelay has to see the session RUNNING at this time.
    if (entry->ReattachDelay && entry->LastState == NET_ADAPTER_RUNNING) {
        resetAt = entry->RunningSince + NET_ADAPTER_REATTACH_RESET_MILLISECONDS;
        if (resetAt < deadline) {
            deadline = resetAt;
        }
    }
    return deadline;
}

/**
 * @brief Finds the next port with a driver message, starting at g_nextMessagePort.
 * Only the worker creates and destroys sessions, so it reads the client of a port
 * in g_sessionPorts without the lock.
 * @return Slot of the port, or NET_ADAPTER_LIMIT if no driver sent a message.
 */
static uint32_t
__FindMessagePort(void)
{
    for (uint32_t i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        uint32_t slot = (g_nextMessagePort + i) % NET_ADAPTER_LIMIT;

        if ((g_sessionPorts & (1U << slot)) && NetAdapterTransportHasMessage(&g_adapters[slot])) {
            return slot;
        }
    }
    return NET_ADAPTER_LIMIT;
}

bool
NetworkAdapterRegistryHasMessage(void)
{
    // The answer is kept, so NetworkAdapterRegistryRunMessage does not ask the
    // clients again.
    g_messagePort = __FindMessagePort();
    return g_messagePort != NET_ADAPTER_LIMIT;
}

void
NetworkAdapterRegistryRunMessage(
    _In_ uint64_t now)
{
    struct AdapterEntry* entry;

    if (g_messagePort == NET_ADAPTER_LIMIT) {
        return;
    }

    // The next message is searched from the port behind this one, so the ports
    // take turns.
    entry = &g_adapters[g_messagePort];
    g_nextMessagePort = g_messagePort + 1;
    g_messagePort = NET_ADAPTER_LIMIT;

    // The requests that follow from the message are sent at the end of the pass.
    (void)NetworkAdapterRegistryLockScan();
    NetAdapterTransportReadMessage(entry, now / NSEC_PER_MSEC);
    NetworkAdapterRegistryMarkPortLocked(entry);
    NetworkAdapterRegistryUnlock();
}

/**
 * @brief Visits one port at the end of a pass: attach a waiting driver, send the
 * next requests of the session and advance the port state. The visit is one
 * worker section in g_lockStats.
 * @param slot Slot of the port in the registry.
 * @param now Time of the end of the pass in milliseconds.
 * @param lastReading Last clock reading of the worker in nanoseconds.
 * @return Clock reading at the end of the visit.
 */
static uint64_t
__VisitPort(
    _In_ uint32_t slot,
    _In_ uint64_t now,
    _In_ uint64_t lastReading)
{
    struct AdapterEntry* entry = &g_adapters[slot];
    uint64_t             acquiredAt = NetworkAdapterRegistryLockWorker(lastReading);
    bool                 hasMore = false;

    __AttachPendingPort(entry, now);
    if (__EntryHasSession(entry)) {
        hasMore = NetAdapterTransportSendRequests(entry, now);
        __UpdatePort(entry);
    }

    // The deadline covers everything that has changed up to here. The mark goes
    // last, so a change that this visit made to its own port asks for no second
    // one. A port with more requests than its budget is due at once.
    g_dueAt[slot] = hasMore ? 0 : __EntryDeadline(entry, now);
    atomic_fetch_and(&g_changedPorts, ~(1U << slot));
    return NetworkAdapterRegistryUnlockWorker(acquiredAt);
}

void
NetworkAdapterRegistryEndPass(
    _In_ uint64_t now)
{
    uint64_t milliseconds = now / NSEC_PER_MSEC;
    uint64_t lastReading = now;

    // Only the ports that changed or are due take the lock, and it is given back
    // for each port, so a caller that waits for it waits for the work of one. A
    // visit can change another port, for example when port 0 adds or removes ports.
    // The mark of a port behind it is seen here, and that of a port before it by
    // NetworkAdapterRegistryNextDeadline.
    for (uint32_t i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        if ((atomic_load(&g_changedPorts) & (1U << i)) || milliseconds >= g_dueAt[i]) {
            lastReading = __VisitPort(i, milliseconds, lastReading);
        }
    }
}

uint64_t
NetworkAdapterRegistryNextDeadline(void)
{
    uint64_t earliest = NET_ADAPTER_DEADLINE_NONE;

    // A port that changed after its last visit has work now. Zero has always
    // passed.
    if (atomic_load(&g_changedPorts) != 0) {
        return 0;
    }

    for (uint32_t i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        if (g_dueAt[i] < earliest) {
            earliest = g_dueAt[i];
        }
    }
    return earliest == NET_ADAPTER_DEADLINE_NONE ? NET_ADAPTER_DEADLINE_NONE : earliest * NSEC_PER_MSEC;
}

oserr_t
NetworkAdapterRegistryInitialize(
    _In_ int eventSet,
    _In_ int wake)
{
    TRACE("NetworkAdapterRegistryInitialize: eventSet=%d wake=%d", eventSet, wake);

    if (g_initialized) {
        WARNING("NetworkAdapterRegistryInitialize: already initialized");
        return OS_EEXISTS;
    }
    if (eventSet < 0 || wake < 0) {
        ERROR("NetworkAdapterRegistryInitialize: invalid descriptors eventSet=%d wake=%d", eventSet, wake);
        return OS_EINVALPARAMS;
    }

    // No port exists, so no slot is due.
    for (int i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        g_dueAt[i] = NET_ADAPTER_DEADLINE_NONE;
    }

    NetworkAdapterRegistryLockInitialize();
    g_eventSet = eventSet;
    g_wake = wake;
    g_initialized = true;
    return OS_EOK;
}

/**
 * @brief Install the current callbacks on the session of an entry, and tell
 * the consumer what it would have heard before its hooks were installed: the
 * state of the port, then its link if the driver has reported one, and last
 * the removal of a port that is REMOVING. A consumer that drops a port when it
 * hears Removed is not told anything more about it by the replay.
 *
 * The driver reports a link only when it changes, and a link sequence of zero
 * means it has not reported one yet. Without the replay a late consumer would
 * not learn the link until it changes again.
 */
static void
__ReplayPort(
    _In_ struct AdapterEntry* entry)
{
    NetAdapterCallbacks_t callbacks = __AdapterCallbacks(entry);
    NetAdapterStatus_t    status;

    NetAdapterSetCallbacks(entry->Adapter, &callbacks);

    NetAdapterGetStatus(entry->Adapter, &status);
    __OnState(entry, &status);
    if (entry->Adapter->Link.sequence != 0) {
        __OnLink(entry, &entry->Adapter->Link);
    }
    if (entry->State == ADAPTER_ENTRY_REMOVING) {
        __OnRemoved(entry);
    }
}

void
NetworkAdapterRegistrySetHooks(
    _In_ const NetworkAdapterRegistryHooks_t* hooks)
{
    TRACE("NetworkAdapterRegistrySetHooks: %s", hooks ? "installing" : "clearing");

    if (!g_initialized) {
        WARNING("NetworkAdapterRegistrySetHooks: not initialized");
        return;
    }
    
    NetworkAdapterRegistryLock();
    if (hooks) {
        g_hooks = *hooks;
    } else {
        memset(&g_hooks, 0, sizeof(g_hooks));
    }
    
    // Give every session the new callbacks and bring a late consumer up to
    // date before any new packets arrive.
    for (int i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        if (__EntryHasSession(&g_adapters[i])) {
            __ReplayPort(&g_adapters[i]);
        }
    }
    NetworkAdapterRegistryUnlock();
}

#ifdef VALI_NET_ADAPTER_TESTS
oserr_t
NetworkAdapterRegistryTestAttach(
    _In_ uuid_t device,
    _In_ uuid_t driver)
{
    if (!g_initialized || !device || !driver) {
        return OS_EINVALPARAMS;
    }
    NetworkAdapterRegistryLock();
    NetworkAdapterRegistryDiscoverLocked(device, driver, 0);
    struct AdapterEntry* entry = NetworkAdapterRegistryFindPortLocked(device, 0);
    oserr_t status = OS_EUNKNOWN;
    if (entry && (entry->Driver == driver || entry->PendingDriver == driver)) {
        status = OS_EOK;
    }
    NetworkAdapterRegistryUnlock();
    NetworkAdapterRegistryWakeWorker();
    return status;
}
#endif

#ifdef VALI_VIRTIO_NET_TESTS
oserr_t
NetworkAdapterRegistryTestFindVirtual(
    _Out_ uuid_t* deviceOut)
{
    if (!g_initialized || deviceOut == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr_t status = OS_ENOENT;
    NetworkAdapterRegistryLock();
    for (int i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        if (!g_adapters[i].Adapter) {
            continue;
        }
        NetAdapterSnapshot_t snapshot;
        NetAdapterSnapshot(g_adapters[i].Adapter, &snapshot);
        if (snapshot.Info.medium == CTT_NETADAPTER_MEDIUM_VIRTUAL) {
            *deviceOut = g_adapters[i].Device;
            status = OS_EOK;
            break;
        }
    }
    NetworkAdapterRegistryUnlock();
    return status;
}
#endif
