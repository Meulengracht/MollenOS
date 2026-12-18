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
 * The Internet socket layer: the layer as a module, socket record lifecycle
 * (open, close and release), pipe validation, the work source and the end of a
 * pass. Control operations, published addresses and options live in control.c.
 * See inet-private.h for the records and the rules of the threads.
 */

#include "inet-private.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

/**
 * Records.
 */

oserr_t
NetInetResolveRecord(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ NetInetRecord_t**         recordOut)
{
    NetInetRecord_t* record;

    if (inet == NULL || ref == NULL || ref->Slot >= inet->Config.MaxSockets || ref->Generation == 0) {
        return OS_EINVALPARAMS;
    }
    record = &inet->Records[ref->Slot];
    if (atomic_load_explicit(&record->State, memory_order_acquire) != NET_INET_RECORD_OPEN ||
        atomic_load_explicit(&record->Generation, memory_order_relaxed) != ref->Generation) {
        return OS_ENOENT;
    }
    *recordOut = record;
    return OS_EOK;
}

// Takes a free record for a new socket. Returns NULL if every record is in use.
static NetInetRecord_t*
__TakeRecord(
    _In_ NetInet_t* inet)
{
    uint32_t i;

    for (i = 0; i < inet->Config.MaxSockets; i++) {
        int expected = NET_INET_RECORD_FREE;
        if (atomic_compare_exchange_strong(&inet->Records[i].State, &expected, NET_INET_RECORD_OPENING)) {
            return &inet->Records[i];
        }
    }
    return NULL;
}

// Fills in a record that was just taken. Nothing else touches a record in
// OPENING, so the fields are plain writes. Storing OPEN publishes them.
static void
__SetupRecord(
    _In_ NetInetRecord_t*       record,
    _In_ enum NetInetSocketKind kind,
    _In_ uint64_t               key,
    _In_ const NetInetPipe_t*   send,
    _In_ const NetInetPipe_t*   receive)
{
    record->Kind = kind;
    record->Key = key;
    record->Send = *send;
    record->Receive = *receive;
    atomic_store_explicit(&record->ResultState, NET_INET_RESULT_IDLE, memory_order_relaxed);
    atomic_store_explicit(&record->LastError, OS_EOK, memory_order_relaxed);
    atomic_store_explicit(&record->PublishedLocal, 0, memory_order_relaxed);
    atomic_store_explicit(&record->PublishedPeer, 0, memory_order_relaxed);
    atomic_store_explicit(&record->Broadcast, NET_INET_BROADCAST_DENIED, memory_order_relaxed);
    record->PipeState = NET_INET_PIPES_USABLE;
    memset(&record->Udp, 0, sizeof(record->Udp));
    record->Udp.State = NET_INET_UDP_NONE;
    record->Udp.Broadcast = NET_INET_BROADCAST_DENIED;
    record->Udp.HeldState = NET_INET_HELD_NONE;
    record->Udp.SendsInFlight = 0;
}

// Tells if a pipe was given with a capacity its shared header shows.
static bool
__PipeIsValid(
    _In_ const NetInetPipe_t* pipe)
{
    return pipe != NULL && pipe->Stream != NULL && pipe->Capacity != 0 && pipe->Stream->capacity == pipe->Capacity;
}

bool
NetInetPipeIsUsable(
    _In_ NetInet_t*           inet,
    _In_ NetInetRecord_t*     record,
    _In_ const NetInetPipe_t* pipe)
{
    if (record->PipeState == NET_INET_PIPES_BROKEN) {
        return false;
    }
    if (pipe->Stream->capacity == pipe->Capacity) {
        return true;
    }

    // The client changed the shared header. The libds functions trust it, so
    // the pipes of the socket are not used again.
    record->PipeState = NET_INET_PIPES_BROKEN;
    inet->Stats.BrokenPipes++;
    WARNING("NET-INET: a pipe of socket %u shows capacity %zu instead of %zu, the socket stops using its pipes",
            (uint32_t)(record - inet->Records), pipe->Stream->capacity, pipe->Capacity);
    return false;
}

/**
 * Opening and closing sockets.
 */

oserr_t
NetInetSetHooks(
    _In_ NetInet_t*            inet,
    _In_ const NetInetHooks_t* hooks)
{
    uint32_t i;

    if (inet == NULL || hooks == NULL || hooks->Released == NULL) {
        return OS_EINVALPARAMS;
    }
    for (i = 0; i < inet->Config.MaxSockets; i++) {
        if (atomic_load(&inet->Records[i].State) != NET_INET_RECORD_FREE) {
            return OS_EBUSY;
        }
    }
    inet->Hooks = *hooks;
    return OS_EOK;
}

oserr_t
NetInetSocketOpen(
    _In_  NetInet_t*             inet,
    _In_  enum NetInetSocketKind kind,
    _In_  uint64_t               client,
    _In_  uint64_t               key,
    _In_  const NetInetPipe_t*   send,
    _In_  const NetInetPipe_t*   receive,
    _Out_ NetInetSocketRef_t*    refOut)
{
    NetInetRecord_t* record;
    uint64_t         generation;
    uint32_t         slot;
    oserr_t          oserr;

    if (inet == NULL || kind != NET_INET_SOCKET_DATAGRAM || refOut == NULL ||
        !__PipeIsValid(send) || !__PipeIsValid(receive)) {
        return OS_EINVALPARAMS;
    }

    record = __TakeRecord(inet);
    if (record == NULL) {
        return OS_EBUSY;
    }
    slot = (uint32_t)(record - inet->Records);
    __SetupRecord(record, kind, key, send, receive);

    // The endpoint keeps the record until the Released hook of the engine,
    // which is the only place the record is freed.
    oserr = NetOpEndpointOpen(inet->Engine, client, slot, &record->Endpoint);
    if (oserr != OS_EOK) {
        // OS_EBUSY for a full client table, OS_ENOTCONNECTED while the stack
        // shuts down. Nothing saw the record, so it is free again at once.
        atomic_store_explicit(&record->State, NET_INET_RECORD_FREE, memory_order_release);
        return oserr;
    }

    // A new generation makes every reference to an earlier socket of the
    // slot stale.
    generation = atomic_load_explicit(&record->Generation, memory_order_relaxed) + 1;
    atomic_store_explicit(&record->Generation, generation, memory_order_relaxed);
    atomic_store_explicit(&record->State, NET_INET_RECORD_OPEN, memory_order_release);
    refOut->Slot = slot;
    refOut->Generation = generation;
    return OS_EOK;
}

oserr_t
NetInetSocketClose(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref)
{
    NetInetRecord_t* record;
    oserr_t          oserr;

    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    // OS_ENOENT for a socket that is closed already.
    return NetOpEndpointClose(inet->Engine, &record->Endpoint);
}

// Engine Released hook: the socket endpoint is closed and has no pending
// operations left. Close the UDP socket so no further datagrams touch the
// pipes, then free the record before notifying the socket manager. Runs on the
// worker.
static void
__OnEndpointReleased(
    _In_ void*    context,
    _In_ uint64_t endpointKey)
{
    NetInet_t*       inet = context;
    NetInetRecord_t* record = &inet->Records[endpointKey];
    uint64_t         bit = NetInetBit((uint32_t)endpointKey);
    uint64_t         key = record->Key;
    oserr_t          oserr;

    if (record->Udp.State == NET_INET_UDP_OPEN) {
        oserr = NetUdpSocketClose(inet->Udp, &record->Udp.Socket);
        if (oserr != OS_EOK) {
            ERROR("NET-INET: closing the UDP socket of socket %u failed: %u", (uint32_t)endpointKey, oserr);
        }
        record->Udp.State = NET_INET_UDP_NONE;
    }

    // A datagram that waited for room is not ended, since its pipe goes away
    // with the socket. The bits of the socket are cleared, so no work is done
    // for it any more. A bit that SendReady sets after this finds the record
    // free and is ignored (NetInetSendFromPipe).
    inet->TakenMask &= ~bit;
    inet->WaitMask &= ~bit;
    inet->NotifyMask &= ~bit;
    atomic_fetch_and(&inet->ReadyMask, ~bit);
    memset(&record->Send, 0, sizeof(record->Send));
    memset(&record->Receive, 0, sizeof(record->Receive));
    atomic_store_explicit(&record->State, NET_INET_RECORD_FREE, memory_order_release);

    if (inet->Hooks.Released != NULL) {
        inet->Hooks.Released(inet->Hooks.Context, key);
    }
}

/**
 * Sending wake-up, work source and pass-end notifications.
 */

oserr_t
NetInetSocketSendReady(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref)
{
    NetInetRecord_t* record;
    uint64_t         bit;
    uint64_t         before;
    oserr_t          oserr;

    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Skip waking the worker if the ready bit was already set.
    bit = NetInetBit(ref->Slot);
    before = atomic_fetch_or(&inet->ReadyMask, bit);
    if ((before & bit) == 0) {
        inet->Services.WakeWorker(inet->Services.CoreContext);
    }
    return OS_EOK;
}

static bool
__HasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetInet_t* inet = context;

    return inet->TakenMask != 0 || atomic_load_explicit(&inet->ReadyMask, memory_order_relaxed) != 0;
}

// Serves ready sockets in slot order. ReadyMask is swapped again only after
// every socket in TakenMask has been served, preventing one busy socket from
// starving others.
static void
__RunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetInet_t* inet = context;
    uint32_t   slot;

    if (inet->TakenMask == 0) {
        inet->TakenMask = atomic_exchange(&inet->ReadyMask, 0);
        if (inet->TakenMask == 0) {
            return;
        }
    }
    slot = (uint32_t)__builtin_ctzll(inet->TakenMask);
    inet->TakenMask &= ~NetInetBit(slot);
    NetInetSendFromPipe(inet, slot, now);
}

// Notifies each socket once for all datagrams written to its receive pipe
// during the pass. See NetModule_t.OnPassEnd.
static void
__OnPassEnd(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetInetNotifyReceived(context);
}

/**
 * The layer as a module.
 */

// Returns true when every socket record is free. Sockets are freed by the
// engine's Released hook once quiescing closes every endpoint.
static bool
__IsIdle(
    _In_ void* context)
{
    NetInet_t* inet = context;
    uint32_t   i;

    for (i = 0; i < inet->Config.MaxSockets; i++) {
        if (atomic_load_explicit(&inet->Records[i].State, memory_order_acquire) != NET_INET_RECORD_FREE) {
            return false;
        }
    }
    return true;
}

static void
__Free(
    _In_ NetInet_t* inet)
{
    free(inet->Records);
    free(inet);
}

static void
__Destroy(
    _In_ void* context)
{
    __Free(context);
}

static bool
__ConfigIsValid(
    _In_ const NetInetConfig_t* config)
{
    return config->MaxSockets != 0 && config->MaxSockets <= NET_INET_MAX_SOCKETS &&
           config->SendsPerSocket != 0 && config->SendBudget != 0;
}

// Sets the layer's hooks and bind/connect handlers on the operation engine.
static oserr_t
__ConfigureEngine(
    _In_ NetInet_t*     inet,
    _In_ NetOpEngine_t* engine)
{
    NetOpHooks_t hooks = {
        .Context = inet,
        .Deliver = NetInetOnOperationDelivered,
        .Released = __OnEndpointReleased
    };
    oserr_t oserr;

    oserr = NetOpSetHooks(engine, &hooks);
    if (oserr != OS_EOK) {
        ERROR("NET-INET: setting the operation engine hooks failed: %u", oserr);
        return oserr;
    }

    // Both bind and connect complete synchronously inside Start, so neither
    // needs a Cancel handler.
    oserr = NetOpSetHandlers(engine, NET_OP_BIND, NetInetStartAddressOperation, NULL);
    if (oserr != OS_EOK) {
        ERROR("NET-INET: setting the bind handler failed: %u", oserr);
        return oserr;
    }
    oserr = NetOpSetHandlers(engine, NET_OP_CONNECT, NetInetStartAddressOperation, NULL);
    if (oserr != OS_EOK) {
        ERROR("NET-INET: setting the connect handler failed: %u", oserr);
        return oserr;
    }
    inet->Engine = engine;
    return OS_EOK;
}

oserr_t
NetInetAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetUdp_t*                  udp,
    _In_  NetOpEngine_t*             engine,
    _In_  const NetInetConfig_t*     config,
    _Out_ NetInet_t**                inetOut)
{
    NetModule_t module;
    NetInet_t*  inet;
    uint32_t    i;
    oserr_t     oserr;

    if (services == NULL || udp == NULL || engine == NULL || config == NULL || inetOut == NULL ||
        !__ConfigIsValid(config)) {
        return OS_EINVALPARAMS;
    }

    inet = calloc(1, sizeof(NetInet_t));
    if (inet == NULL) {
        ERROR("NET-INET: failed to allocate the Internet socket layer");
        return OS_EOOM;
    }
    inet->Records = calloc(config->MaxSockets, sizeof(NetInetRecord_t));
    if (inet->Records == NULL) {
        ERROR("NET-INET: failed to allocate %u socket records", config->MaxSockets);
        free(inet);
        return OS_EOOM;
    }
    inet->Services = *services;
    inet->Config = *config;
    inet->Udp = udp;
    atomic_init(&inet->ReadyMask, 0);
    for (i = 0; i < config->MaxSockets; i++) {
        inet->Records[i].Inet = inet;
        atomic_init(&inet->Records[i].State, NET_INET_RECORD_FREE);
        atomic_init(&inet->Records[i].Generation, 0);
    }

    oserr = __ConfigureEngine(inet, engine);
    if (oserr != OS_EOK) {
        __Free(inet);
        return oserr;
    }

    memset(&module, 0, sizeof(module));
    module.Name = "inet";
    module.Context = inet;
    module.Work = (NetSchedulerSource_t) { .Context = inet, .HasWork = __HasWork, .RunOne = __RunOne };
    module.OnPassEnd = __OnPassEnd;
    module.IsIdle = __IsIdle;
    module.Destroy = __Destroy;
    oserr = services->AddModule(services->CoreContext, &module, NULL);
    if (oserr != OS_EOK) {
        ERROR("NET-INET: adding the Internet socket layer to the stack failed: %u", oserr);
        __Free(inet);
        return oserr;
    }
    *inetOut = inet;
    return OS_EOK;
}

void
NetInetGetStats(
    _In_  NetInet_t*      inet,
    _Out_ NetInetStats_t* statsOut)
{
    uint32_t i;

    *statsOut = inet->Stats;
    statsOut->Sockets = 0;
    for (i = 0; i < inet->Config.MaxSockets; i++) {
        if (atomic_load(&inet->Records[i].State) != NET_INET_RECORD_FREE) {
            statsOut->Sockets++;
        }
    }
}
