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
 * Global adapter registry and worker loop: the table of ports, the hooks and
 * their replay, attaching drivers, the entry states, device discovery and
 * removal, and the worker.
 *
 * Public functions here and in registry-calls.c take the registry lock
 * (registry-lock.c), record what the caller wants (like closing a port or
 * queueing a frame), and wake the worker thread. The worker runs all adapter
 * logic under that same lock: attaching drivers, polling Gracht IPC, and
 * advancing each port's state machine. Consumer callbacks run with the lock
 * held, so they must never block or call back into NetworkAdapterRegistry*.
 * They run on the worker, and also on the thread of a caller that removes a
 * device, installs hooks, starts a port or retries one.
 *
 * On each pass the worker takes the lock once for each of the
 * NET_ADAPTER_LIMIT registry slots, also a free one, and gives it back before
 * the next. The lock is handed to waiting callers in order, so a caller waits
 * for at most the work of one port of the worker, which is limited by
 * NET_ADAPTER_WORK_BUDGET, plus the callers ahead of it. The wait of callers
 * and the hold time of the worker are measured, see
 * NetworkAdapterRegistryGetLockStats. docs/threading.md has the whole picture.
 *
 * See registry-private.h for the internal registry and transport helpers, and
 * for what each file of the registry holds.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <event.h>
#include <io.h>
#include <ioset.h>
#include <os/usched/job.h>
#include <string.h>
#include <time.h>

#include <ctt_netadapter_service_client.h>

#include "registry-private.h"

static struct AdapterEntry           g_adapters[NET_ADAPTER_LIMIT];
static uint64_t                      g_nextInstanceId = 1;
static NetworkAdapterRegistryHooks_t g_hooks;
static bool                          g_initialized;
static int                           g_eventSet;
static int                           g_wake;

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

static void
__OnLink(
    _In_ void*                             context,
    _In_ const struct ctt_netadapter_link* link)
{
    struct AdapterEntry* entry = context;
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

    // Skip if no driver is waiting, or while waiting out the one-second retry
    // backoff.
    if (entry->State != ADAPTER_ENTRY_WAITING_FOR_DRIVER || now < entry->AttachAfter) {
        if (entry->AttachAfter && now < entry->AttachAfter) {
            TRACE("__AttachPendingPort: backoff device=%u port=%u retry_in=%llu ms",
                  entry->Device, entry->Port, entry->AttachAfter - now);
        }
        return;
    }

    // Stop attaching if 64-bit instance IDs ever reach the limit, since a wrap
    // could make a stale instance ID match a brand-new session.
    if (g_nextInstanceId == UINT64_MAX) {
        ERROR("__AttachPendingPort: adapter instance identities are used up");
        return;
    }

    // Space attach attempts at least one second apart so a failing driver cannot
    // spin the worker loop.
    entry->AttachAfter = now + NET_ADAPTER_ATTACH_RETRY_MILLISECONDS;
    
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
        .Client = client
    };
    // Publish the new identity before a removal or GET_INFO response can arrive.
    NetAdapterGetStatus(adapter, &adapterStatus);
    __OnState(entry, &adapterStatus);
}

/**
 * @brief Set the driver that attaches to a port once it has no session. A
 * CLOSED port goes back to waiting for a driver. In any other state the entry
 * keeps its state, and the driver replaces one that was announced before.
 */
static void
__SetPendingDriver(
    _In_ struct AdapterEntry* entry,
    _In_ uuid_t               driver)
{
    entry->PendingDriver = driver;
    if (entry->State == ADAPTER_ENTRY_CLOSED) {
        entry->State = ADAPTER_ENTRY_WAITING_FOR_DRIVER;
    }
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
 * @brief Remove a port that is gone, because its device was removed or a
 * replacement driver no longer has it. The port is reported through the
 * Removed hook, and then the entry is given up: at once if it has no session,
 * or else when the session has closed (see __FinishClose).
 *
 * A REMOVING entry keeps its device, port and instance while the session
 * closes, so this function can be called again for the same port, for example
 * when the removal of a device arrives twice. The port is reported only the
 * first time. Every call drops a driver that was announced since.
 */
static void
__RemovePort(
    _In_ struct AdapterEntry* entry)
{
    TRACE("RemovePort: device=%u port=%u instance=%llu state=%u",
          entry->Device, entry->Port, entry->InstanceId, entry->State);
    if (entry->State != ADAPTER_ENTRY_REMOVING && entry->InstanceId != 0) {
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
    TRACE("NetworkAdapterRegistryRemoveLocked: device=%u", device);

    // Clear waiting drivers and close all open ports for this device. Quarantined
    // ports hold their shared buffers until a retry confirms the close. A port
    // that is still closing after an earlier removal is not reported again.
    for (int i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        struct AdapterEntry* entry = &g_adapters[i];
        if (!__EntryIsInUse(entry) || entry->Device != device) {
            continue;
        }
        __RemovePort(entry);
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
 * QUARANTINED or FAILED is logged as a warning, together with its last error.
 */
static void
__LogStateChange(
    _In_ struct AdapterEntry*        entry,
    _In_ const NetAdapterSnapshot_t* snapshot)
{
    if (snapshot->State == entry->LastState) {
        return;
    }
    entry->LastState = snapshot->State;

    if (snapshot->State == NET_ADAPTER_QUARANTINED || snapshot->State == NET_ADAPTER_FAILED) {
        WARNING("netadapter device=%u port=%u state=%u error=%u",
            entry->Device,
            entry->Port,
            snapshot->State,
            snapshot->LastError
        );
    }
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
            __RemovePort(entry);
        }
    }
}

/**
 * @brief Destroy the session of a CLOSING or REMOVING entry once the session
 * is CLOSED or FAILED, and move the entry on. A QUARANTINED session never gets
 * here, so its buffers stay allocated and no replacement driver can attach
 * over them until a retry resolves it.
 *
 * A driver that waits attaches next, so the entry goes to WAITING_FOR_DRIVER.
 * Otherwise a CLOSING entry goes to CLOSED and keeps its instance, and a
 * REMOVING entry becomes free. A REMOVING entry also loses its instance when a
 * driver waits, because that driver attaches to a new port.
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
    // the last packet wakes the worker, which tries again.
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
        .PendingDriver = entry->PendingDriver
    };
}

/**
 * @brief Run the periodic work of one port that has a session: log a changed
 * adapter state, let port 0 add and remove the other ports of its device, and
 * destroy a session that has finished closing.
 */
static void
__UpdatePort(
    _In_ struct AdapterEntry* entry)
{
    NetAdapterSnapshot_t snapshot;

    NetAdapterSnapshot(entry->Adapter, &snapshot);
    __LogStateChange(entry, &snapshot);

    // The GET_INFO reply of port 0 tells how many ports the device has. Both
    // steps run on every pass and change nothing once the registry matches
    // the count, so a port that found no free slot is added on a later pass.
    if (entry->Port == 0 && !__EntryIsClosing(entry) && snapshot.Info.port_count) {
        __AddPortsOfDevice(entry, snapshot.Info.port_count);
        __RemovePortsBeyond(entry->Device, snapshot.Info.port_count);
    }

    __FinishClose(entry, &snapshot);
}

/** 
 * @brief Wait for an IPC event or wake signal, up to NET_ADAPTER_WORKER_WAIT_MILLISECONDS.
 * @param busy true if a port hit its per-poll work budget and still has queued
 *             work, in which case we poll again immediately without sleeping.
 */
static void
__WaitForWork(
    _In_ bool busy)
{
    struct ioset_event events[NET_ADAPTER_LIMIT + 2];
    int                count;
    struct timespec    until;
    struct timespec*   untilPointer = &until;
    uint64_t           untilNanoseconds;
    TRACE("WaitForWork: %s", busy ? "immediate reschedule" : "waiting for work");
    
    // Client traffic and API calls wake ioset_wait right away. The short sleep
    // only drives retry timers and periodic polls when traffic is idle.
    // ioset_wait takes a time on the monotonic clock.
    untilNanoseconds = NetworkAdapterRegistryMonotonicNanoseconds();
    if (untilNanoseconds == 0) {
        // The clock could not be read (the helper returns 0 then). A busy
        // worker still polls again at once, with a deadline that has passed.
        // An idle worker waits without an end: traffic and API calls still
        // wake it, and it never spins.
        WARNING_ONCE(netd_registry_clock, "__WaitForWork: the monotonic clock cannot be read, "
                     "idle waits have no end");
        untilNanoseconds = 1;
        if (!busy) {
            untilPointer = NULL;
        }
    } else if (!busy) {
        untilNanoseconds += (uint64_t)NET_ADAPTER_WORKER_WAIT_MILLISECONDS * NSEC_PER_MSEC;
    }
    until.tv_sec = (time_t)(untilNanoseconds / NSEC_PER_SEC);
    until.tv_nsec = (long)(untilNanoseconds % NSEC_PER_SEC);
    
    count = ioset_wait(g_eventSet, events, NET_ADAPTER_LIMIT + 2, untilPointer);
    for (int i = 0; i < count; ++i) {
        // Drain the wake signal so the next ioset_wait sleeps normally.
        if (events[i].data.iod == g_wake) {
            unsigned int value;
            (void)read(g_wake, &value, sizeof(value));
        }
    }
}

/**
 * @brief Services every registry slot once: attach a waiting driver, poll the
 * IPC of a session and advance the port state. The lock is taken and given
 * back for each slot, also a free one, so a caller that waits for it waits for
 * the work of one port. Each slot is one worker section in g_lockStats.
 * Returns true if a port still has work.
 */
static bool
__ServicePorts(
    _In_ uint64_t now)
{
    bool busy = false;

    for (int i = 0; i < NET_ADAPTER_LIMIT; ++i) {
        uint64_t acquiredAt = NetworkAdapterRegistryLockWorker();

        __AttachPendingPort(&g_adapters[i], now);
        if (__EntryHasSession(&g_adapters[i])) {
            busy |= NetAdapterTransportPoll(&g_adapters[i], now);
            __UpdatePort(&g_adapters[i]);
        }
        NetworkAdapterRegistryUnlockWorker(acquiredAt);
    }
    return busy;
}

static void
__WorkerMain(
    _In_ void* unused0,
    _In_ void* cancellationToken)
{
    (void)unused0;
    TRACE("Worker: starting");
    while (usched_is_cancelled(cancellationToken) == false) {
        uint64_t now;
        bool     busy = false;
        
        // Use a monotonic clock in milliseconds so wall-clock adjustments never
        // break retry deadlines.
        now = NetworkAdapterRegistryMonotonicNanoseconds() / NSEC_PER_MSEC;
        
        busy = __ServicePorts(now);

        __WaitForWork(busy);
    }
}

oserr_t
NetworkAdapterRegistryInitialize(void)
{
    struct usched_job_parameters params;
    uuid_t                       workerID;
    int                          status;
    TRACE("NetworkAdapterRegistryInitialize: starting");
    
    if (g_initialized) {
        WARNING("NetworkAdapterRegistryInitialize: already initialized");
        return OS_EEXISTS;
    }
    
    NetworkAdapterRegistryLockInitialize();
    g_eventSet = ioset(0);
    g_wake     = eventd(0, EVT_RESET_EVENT);
    if (g_eventSet < 0 || g_wake < 0) {
        ERROR("NetworkAdapterRegistryInitialize: failed to initialize I/O resources eventSet=%d wake=%d",
              g_eventSet, g_wake);
        if (g_eventSet >= 0) {
            close(g_eventSet);
        }
        if (g_wake >= 0) {
            close(g_wake);
        }
        return OS_EUNKNOWN;
    }
    
    status = ioset_ctrl(
        g_eventSet,
        IOSET_ADD,
        g_wake,
        &(struct ioset_event){
            .events = IOSETSYN,
            .data.iod = g_wake
        }
    );
    if (status < 0) {
        ERROR("NetworkAdapterRegistryInitialize: failed to add wake event to event set");
        close(g_eventSet);
        close(g_wake);
        return OS_EUNKNOWN;
    }

    usched_job_parameters_init(&params);
    params.detached = true;
    workerID = usched_job_queue3(__WorkerMain, NULL, &params);
    if (workerID == UUID_INVALID) {
        ERROR("NetworkAdapterRegistryInitialize: failed to create worker thread");
        close(g_eventSet);
        close(g_wake);
        return OS_EOOM;
    }
    
    g_initialized = true;
    TRACE("NetworkAdapterRegistryInitialize: completed successfully");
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
