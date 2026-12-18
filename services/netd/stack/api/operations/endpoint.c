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
 * Endpoints and clients of the socket operation engine, and resuming the
 * delivery of an endpoint. An endpoint is what a socket is to the engine. See
 * operation.h for its life, and operations-private.h for the records.
 */

#include "operations-private.h"
#include <ddk/utils.h>
#include <string.h>

/**
 * Endpoints.
 */

oserr_t
NetOpLockAndResolveEndpoint(
    _In_  NetOpEngine_t*            engine,
    _In_  const NetOpEndpointRef_t* ref,
    _Out_ uint32_t*                 indexOut)
{
    NetOpEndpointRecord_t* endpoint;

    NetOpLock(engine);
    if (ref == NULL || !NetSlotIsInRange(ref->Slot, ref->Generation, engine->Config.MaxEndpoints)) {
        return OS_EINVALPARAMS;
    }
    endpoint = &engine->Endpoints[ref->Slot];
    if (endpoint->State == NET_OP_ENDPOINT_FREE || endpoint->Generation != ref->Generation) {
        return OS_ENOENT;
    }
    *indexOut = ref->Slot;
    return OS_EOK;
}

/**
 * Clients.
 */

// Finds the record of a client. Returns NET_SLOT_NONE if the client has no
// record, which means it has no endpoint.
static uint32_t
__ClientFindLocked(
    _In_ const NetOpEngine_t* engine,
    _In_ uint64_t             id)
{
    uint32_t i;

    for (i = 0; i < engine->Config.MaxClients; i++) {
        if (engine->Clients[i].State == NET_OP_CLIENT_IN_USE && engine->Clients[i].Id == id) {
            return i;
        }
    }
    return NET_SLOT_NONE;
}

// Finds a client record that belongs to no client. Nothing is changed, so the
// caller decides when the record is taken. Returns NET_SLOT_NONE if every
// record is in use.
static uint32_t
__ClientFindFreeLocked(
    _In_ const NetOpEngine_t* engine)
{
    uint32_t i;

    for (i = 0; i < engine->Config.MaxClients; i++) {
        if (engine->Clients[i].State == NET_OP_CLIENT_FREE) {
            return i;
        }
    }
    return NET_SLOT_NONE;
}

/**
 * Opening and closing endpoints.
 */

oserr_t
NetOpEndpointOpen(
    _In_  NetOpEngine_t*      engine,
    _In_  uint64_t            client,
    _In_  uint64_t            key,
    _Out_ NetOpEndpointRef_t* endpointOut)
{
    NetOpEndpointRecord_t* endpoint;
    NetOpClientRecord_t*   clientRecord;
    uint32_t               clientIndex;
    uint32_t               index;
    oserr_t                oserr;

    if (engine == NULL || endpointOut == NULL) {
        return OS_EINVALPARAMS;
    }

    NetOpLock(engine);
    if (engine->State == NET_OP_ENGINE_QUIESCING ||
        engine->Config.Hooks.Deliver == NULL || engine->Config.Hooks.Released == NULL) {
        oserr = OS_ENOTCONNECTED;
        goto unlock;
    }

    // A client that has endpoints already has its record. A new client needs
    // a free one, and is refused if the client table is full. The free record
    // is only taken below, once the endpoint record is taken as well, so a
    // refused open has nothing to give back.
    clientIndex = __ClientFindLocked(engine, client);
    if (clientIndex == NET_SLOT_NONE) {
        clientIndex = __ClientFindFreeLocked(engine);
    }
    if (clientIndex == NET_SLOT_NONE) {
        engine->Stats.Refused++;
        oserr = OS_EBUSY;
        goto unlock;
    }
    if (!NetSlotFreeListTake(&engine->FreeEndpoints, &index)) {
        engine->Stats.Refused++;
        oserr = OS_EBUSY;
        goto unlock;
    }

    clientRecord = &engine->Clients[clientIndex];
    if (clientRecord->State == NET_OP_CLIENT_FREE) {
        clientRecord->State = NET_OP_CLIENT_IN_USE;
        clientRecord->Id = client;
    }
    clientRecord->Endpoints++;

    endpoint = &engine->Endpoints[index];
    endpoint->State = NET_OP_ENDPOINT_OPEN;
    endpoint->Key = key;
    endpoint->ClientIndex = clientIndex;
    endpoint->Blocked = false;
    endpoint->ResumeRequested = false;
    NetIndexListInit(&endpoint->Ops);
    endpoint->OpCount = 0;
    endpoint->DoneCount = 0;
    memset(&endpoint->Usage, 0, sizeof(NetOpUsage_t));
    engine->EndpointCount++;

    endpointOut->Slot = index;
    endpointOut->Generation = endpoint->Generation;
    oserr = OS_EOK;

unlock:
    NetOpUnlock(engine);
    return oserr;
}

// Stops holding the completions of an endpoint back, and counts them as
// deliverable again.
static void
__UnblockLocked(
    _In_ NetOpEngine_t*         engine,
    _In_ NetOpEndpointRecord_t* endpoint)
{
    if (!endpoint->Blocked) {
        return;
    }
    endpoint->Blocked = false;
    engine->Deliverable += endpoint->DoneCount;
}

void
NetOpCloseEndpointLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index)
{
    __UnblockLocked(engine, &engine->Endpoints[index]);
    NetOpClosingListAddLocked(engine, index);
    engine->Endpoints[index].State = NET_OP_ENDPOINT_CLOSING;
}

void
NetOpReleaseEndpointLocked(
    _In_ NetOpEngine_t* engine,
    _In_ uint32_t       index)
{
    NetOpEndpointRecord_t* endpoint = &engine->Endpoints[index];
    NetOpClientRecord_t*   client = &engine->Clients[endpoint->ClientIndex];

    client->Endpoints--;
    if (client->Endpoints == 0) {
        // Every operation of the client was freed before its last endpoint,
        // so the usage of the record is zero already.
        memset(client, 0, sizeof(NetOpClientRecord_t));
        client->State = NET_OP_CLIENT_FREE;
    }
    engine->EndpointCount--;

    // The new generation makes every reference to the old endpoint stale. A
    // record that ran out of generations stays FREE and off the free list, so
    // it is never handed out again.
    endpoint->State = NET_OP_ENDPOINT_FREE;
    if (!NetSlotFreeListRelease(&engine->FreeEndpoints, index, &endpoint->Generation)) {
        WARNING("NET-OP: endpoint record %u is retired, the engine holds one endpoint less from now on", index);
    }
}

oserr_t
NetOpEndpointClose(
    _In_ NetOpEngine_t*            engine,
    _In_ const NetOpEndpointRef_t* endpointRef)
{
    uint32_t index;
    oserr_t  oserr;

    if (engine == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = NetOpLockAndResolveEndpoint(engine, endpointRef, &index);
    if (oserr != OS_EOK) {
        goto unlock;
    }
    // Closing twice is refused.
    if (NetOpEndpointIsClosing(&engine->Endpoints[index])) {
        oserr = OS_ENOENT;
        goto unlock;
    }

    NetOpCloseEndpointLocked(engine, index);
    NetOpUnlockAndWake(engine);
    return OS_EOK;

unlock:
    NetOpUnlock(engine);
    return oserr;
}

uint32_t
NetOpClientClose(
    _In_ NetOpEngine_t* engine,
    _In_ uint64_t       client)
{
    NetOpEndpointRecord_t* endpoint;
    uint32_t               clientIndex;
    uint32_t               closed = 0;
    uint32_t               i;

    if (engine == NULL) {
        return 0;
    }

    NetOpLock(engine);
    clientIndex = __ClientFindLocked(engine, client);
    if (clientIndex != NET_SLOT_NONE) {
        for (i = 0; i < engine->Config.MaxEndpoints; i++) {
            endpoint = &engine->Endpoints[i];
            if (endpoint->State == NET_OP_ENDPOINT_OPEN && endpoint->ClientIndex == clientIndex) {
                NetOpCloseEndpointLocked(engine, i);
                closed++;
            }
        }
    }

    if (closed == 0) {
        NetOpUnlock(engine);
        return 0;
    }
    NetOpUnlockAndWake(engine);
    return closed;
}

/**
 * Resuming delivery.
 */

void
NetOpDeliverResume(
    _In_ NetOpEngine_t*            engine,
    _In_ const NetOpEndpointRef_t* endpointRef)
{
    NetOpEndpointRecord_t* endpoint;
    uint32_t               index;

    if (engine == NULL) {
        return;
    }

    // An endpoint that is gone has nothing left to deliver.
    if (NetOpLockAndResolveEndpoint(engine, endpointRef, &index) != OS_EOK) {
        goto unlock;
    }

    endpoint = &engine->Endpoints[index];
    endpoint->ResumeRequested = true;
    __UnblockLocked(engine, endpoint);
    NetOpUnlockAndWake(engine);
    return;

unlock:
    NetOpUnlock(engine);
}
