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
 * The socket operation engine itself: its lock, creating and destroying it,
 * adding it to the stack as a module, setting the handlers, quiescing it and
 * its statistics.
 */

#include "operations-private.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

void
NetOpLock(
    _In_ NetOpEngine_t* engine)
{
    // Without the lock no record can be changed safely. Going on would leave
    // operations stuck in a state nobody moves them out of, so the process
    // stops here instead.
    if (mtx_lock(&engine->Lock) != thrd_success) {
        ERROR("NET-OP: locking the operation engine failed, stopping netd");
        abort();
    }
}

void
NetOpUnlock(
    _In_ NetOpEngine_t* engine)
{
    if (mtx_unlock(&engine->Lock) != thrd_success) {
        ERROR("NET-OP: unlocking the operation engine failed");
    }
}

void
NetOpUnlockAndWake(
    _In_ NetOpEngine_t* engine)
{
    // An engine without a Wake hook has nobody to wake.
    if (engine->Config.Hooks.Wake == NULL) {
        NetOpUnlock(engine);
        return;
    }

    // A published result can finish the last endpoint before Wake returns.
    // ActiveWakes counts this call from before the unlock until after Wake,
    // so NetOpIsIdle stays false and the engine is not freed under the hook.
    atomic_fetch_add_explicit(&engine->ActiveWakes, 1, memory_order_relaxed);
    NetOpUnlock(engine);
    engine->Config.Hooks.Wake(engine->Config.Hooks.WakeContext);
    atomic_fetch_sub_explicit(&engine->ActiveWakes, 1, memory_order_release);
}

/**
 * Creating and destroying an engine.
 */

// Host tests can make one allocation of NetOpEngineCreate fail, which is the
// only way to reach the paths that free what was allocated before it.
// NetOpTestFailAllocation is the number of the allocation that fails, counted
// from 1 and starting at the next allocation. Zero fails none.
#ifdef NET_CORE_TEST_HOOKS
uint32_t NetOpTestFailAllocation;

static bool
__TestAllocationFails(void)
{
    if (NetOpTestFailAllocation == 0) {
        return false;
    }
    NetOpTestFailAllocation--;
    return NetOpTestFailAllocation == 0;
}
#define __ALLOCATION_FAILS() __TestAllocationFails()
#else
#define __ALLOCATION_FAILS() false
#endif

// Allocates zeroed memory for one part of an engine: count entries of
// entrySize bytes. A failure is logged with the count and the name of the
// entries, so the log says which allocation it was. Returns NULL on failure.
static void*
__AllocateZeroed(
    _In_ const char* name,
    _In_ uint32_t    count,
    _In_ size_t      entrySize)
{
    void* memory;

    if (__ALLOCATION_FAILS()) {
        memory = NULL;
    } else {
        memory = calloc(count, entrySize);
    }
    if (memory == NULL) {
        ERROR("NET-OP: failed to allocate %u %s", count, name);
    }
    return memory;
}

// Frees an engine and its record tables. A table that was never allocated is
// NULL, which free accepts.
static void
__FreeEngine(
    _In_ NetOpEngine_t* engine)
{
    free(engine->Ops);
    free(engine->QueueLinks);
    free(engine->EndpointLinks);
    free(engine->CancelLinks);
    free(engine->Endpoints);
    free(engine->ClosingLinks);
    free(engine->Clients);
    free(engine);
}

// Allocates the record tables and the link arrays of a new engine, with the
// sizes of its configuration. It stops at the first allocation that fails. The
// tables that were allocated before stay in the engine, and the caller frees
// them together with it through __FreeEngine.
static oserr_t
__AllocateTables(
    _In_ NetOpEngine_t* engine)
{
    const NetOpConfig_t* config = &engine->Config;

    engine->Ops = __AllocateZeroed("operation records", config->MaxOperations, sizeof(NetOpRecord_t));
    if (engine->Ops == NULL) {
        return OS_EOOM;
    }
    engine->QueueLinks = __AllocateZeroed("queue links", config->MaxOperations, sizeof(NetIndexLink_t));
    if (engine->QueueLinks == NULL) {
        return OS_EOOM;
    }
    engine->EndpointLinks = __AllocateZeroed("endpoint links", config->MaxOperations, sizeof(NetIndexLink_t));
    if (engine->EndpointLinks == NULL) {
        return OS_EOOM;
    }
    engine->CancelLinks = __AllocateZeroed("cancel links", config->MaxOperations, sizeof(NetIndexLink_t));
    if (engine->CancelLinks == NULL) {
        return OS_EOOM;
    }
    engine->Endpoints = __AllocateZeroed("endpoint records", config->MaxEndpoints, sizeof(NetOpEndpointRecord_t));
    if (engine->Endpoints == NULL) {
        return OS_EOOM;
    }
    engine->ClosingLinks = __AllocateZeroed("closing links", config->MaxEndpoints, sizeof(NetIndexLink_t));
    if (engine->ClosingLinks == NULL) {
        return OS_EOOM;
    }
    engine->Clients = __AllocateZeroed("client records", config->MaxClients, sizeof(NetOpClientRecord_t));
    if (engine->Clients == NULL) {
        return OS_EOOM;
    }
    return OS_EOK;
}

// Puts every operation and endpoint record on its free list and empties the
// work lists of a new engine.
static void
__ResetRecords(
    _In_ NetOpEngine_t* engine)
{
    uint32_t i;

    // The free lists are filled back to front, so they hand out the lowest
    // slot first.
    NET_SLOT_FREE_LIST_INIT(&engine->FreeOps, "operation record", engine->Ops, NextFree);
    for (i = engine->Config.MaxOperations; i > 0; i--) {
        engine->Ops[i - 1].Generation = NET_SLOT_FIRST_GENERATION;
        NetSlotFreeListPut(&engine->FreeOps, i - 1);
    }
    NET_SLOT_FREE_LIST_INIT(&engine->FreeEndpoints, "operation endpoint", engine->Endpoints, NextFree);
    for (i = engine->Config.MaxEndpoints; i > 0; i--) {
        engine->Endpoints[i - 1].Generation = NET_SLOT_FIRST_GENERATION;
        NetSlotFreeListPut(&engine->FreeEndpoints, i - 1);
    }
    NetIndexListInit(&engine->DispatchList);
    NetIndexListInit(&engine->DoneList);
    NetIndexListInit(&engine->CancelList);
    NetIndexListInit(&engine->ClosingList);
}

oserr_t
NetOpEngineCreate(
    _In_  const NetOpConfig_t* config,
    _Out_ NetOpEngine_t**      engineOut)
{
    NetOpEngine_t* engine;
    oserr_t        oserr;

    // NET_SLOT_NONE ends the lists of records, so it cannot be a slot itself.
    // Hooks may be omitted here and set later with NetOpSetHooks, but setting
    // only one of Deliver and Released is invalid.
    if (config == NULL || engineOut == NULL ||
        config->MaxOperations == 0 || config->MaxOperations >= NET_SLOT_NONE ||
        config->MaxEndpoints == 0 || config->MaxEndpoints >= NET_SLOT_NONE ||
        config->MaxClients == 0 ||
        (config->Hooks.Deliver == NULL) != (config->Hooks.Released == NULL)) {
        return OS_EINVALPARAMS;
    }

    engine = __AllocateZeroed("operation engine", 1, sizeof(NetOpEngine_t));
    if (engine == NULL) {
        return OS_EOOM;
    }
    engine->Config = *config;
    engine->State = NET_OP_ENGINE_ACCEPTING;
    atomic_init(&engine->ActiveWakes, 0);

    // The tables need the configuration, so they come after it is copied. The
    // lock comes last, so a failure before it has no lock to destroy.
    oserr = __AllocateTables(engine);
    if (oserr != OS_EOK) {
        __FreeEngine(engine);
        return oserr;
    }
    if (mtx_init(&engine->Lock, mtx_plain) != thrd_success) {
        ERROR("NET-OP: failed to create the operation engine lock");
        __FreeEngine(engine);
        return OS_EUNKNOWN;
    }

    __ResetRecords(engine);
    engine->Global.Bytes = config->MaxBytes;
    engine->Global.Descriptors = config->MaxDescriptors;

    *engineOut = engine;
    return OS_EOK;
}

bool
NetOpIsIdle(
    _In_ NetOpEngine_t* engine)
{
    bool idle;

    NetOpLock(engine);
    idle = engine->EndpointCount == 0 && engine->Usage.Operations == 0 &&
           atomic_load_explicit(&engine->ActiveWakes, memory_order_acquire) == 0;
    NetOpUnlock(engine);
    return idle;
}

oserr_t
NetOpEngineDestroy(
    _In_ NetOpEngine_t* engine)
{
    if (engine == NULL) {
        return OS_EINVALPARAMS;
    }
    if (!NetOpIsIdle(engine)) {
        WARNING("NET-OP: the operation engine still has active endpoints, operations or wake hooks");
        return OS_EBUSY;
    }
    mtx_destroy(&engine->Lock);
    __FreeEngine(engine);
    return OS_EOK;
}

/**
 * The engine as a protocol module. The context of a module is a plain pointer,
 * and it is the engine here. Each function below turns it into the typed call
 * of the engine.
 */

static void
__Quiesce(
    _In_ void* context)
{
    NetOpQuiesce(context);
}

static bool
__IsIdle(
    _In_ void* context)
{
    return NetOpIsIdle(context);
}

// The stack destroys its modules only after it found every module idle, so a
// refusal here means that something used the engine after that. The refusal
// is logged and the engine is left in place, since it still holds something.
static void
__Destroy(
    _In_ void* context)
{
    oserr_t oserr;

    oserr = NetOpEngineDestroy(context);
    if (oserr != OS_EOK) {
        ERROR("NET-OP: the operation engine still holds endpoints or operations at teardown: %u", oserr);
    }
}

oserr_t
NetOpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  const NetOpConfig_t*       config,
    _Out_ NetOpEngine_t**            engineOut)
{
    NetOpConfig_t  engineConfig;
    NetModule_t    module;
    NetOpEngine_t* engine;
    oserr_t        oserr;

    if (services == NULL || config == NULL || engineOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // Other threads add work, and the worker may be asleep then. The stack
    // supplies the function that wakes it.
    engineConfig = *config;
    engineConfig.Hooks.Wake = services->WakeWorker;
    engineConfig.Hooks.WakeContext = services->CoreContext;
    oserr = NetOpEngineCreate(&engineConfig, &engine);
    if (oserr != OS_EOK) {
        ERROR("NET-OP: creating the operation engine failed: %u", oserr);
        return oserr;
    }

    memset(&module, 0, sizeof(module));
    module.Name = "operation engine";
    module.Context = engine;
    NetOpGetWorkSource(engine, &module.Work);
    module.Quiesce = __Quiesce;
    module.IsIdle = __IsIdle;
    module.Destroy = __Destroy;
    oserr = services->AddModule(services->CoreContext, &module, NULL);
    if (oserr != OS_EOK) {
        // A refused module was not touched by the stack, so it is freed here.
        // Nothing has used the new engine, so it is idle and the destruction
        // cannot be refused.
        ERROR("NET-OP: adding the operation engine to the stack failed: %u", oserr);
        __Destroy(engine);
        return oserr;
    }
    *engineOut = engine;
    return OS_EOK;
}

oserr_t
NetOpSetHooks(
    _In_ NetOpEngine_t*      engine,
    _In_ const NetOpHooks_t* hooks)
{
    oserr_t oserr = OS_EOK;

    if (engine == NULL || hooks == NULL || hooks->Deliver == NULL || hooks->Released == NULL) {
        return OS_EINVALPARAMS;
    }

    NetOpLock(engine);
    // The worker reads the hooks without the lock, so they cannot be replaced
    // once configured or while endpoints exist.
    if (engine->Config.Hooks.Deliver != NULL || engine->Config.Hooks.Released != NULL ||
        engine->EndpointCount != 0) {
        oserr = OS_EBUSY;
        goto unlock;
    }
    engine->Config.Hooks.Context = hooks->Context;
    engine->Config.Hooks.Deliver = hooks->Deliver;
    engine->Config.Hooks.Released = hooks->Released;
    if (hooks->Wake != NULL) {
        engine->Config.Hooks.Wake = hooks->Wake;
        engine->Config.Hooks.WakeContext = hooks->WakeContext;
    }

unlock:
    NetOpUnlock(engine);
    return oserr;
}

oserr_t
NetOpSetHandlers(
    _In_ NetOpEngine_t* engine,
    _In_ enum NetOpType type,
    _In_ NetOpStart_t   start,
    _In_ NetOpCancel_t  cancel)
{
    oserr_t oserr = OS_EOK;

    if (engine == NULL || type <= NET_OP_NONE || type >= NET_OP_TYPE_COUNT || start == NULL) {
        return OS_EINVALPARAMS;
    }

    NetOpLock(engine);
    // The worker reads the handlers without the lock, so they cannot change
    // once endpoints exist.
    if (engine->EndpointCount != 0) {
        oserr = OS_EBUSY;
        goto unlock;
    }
    engine->Handlers[type].Start = start;
    engine->Handlers[type].Cancel = cancel;

unlock:
    NetOpUnlock(engine);
    return oserr;
}

void
NetOpQuiesce(
    _In_ NetOpEngine_t* engine)
{
    uint32_t i;

    if (engine == NULL) {
        return;
    }

    NetOpLock(engine);
    engine->State = NET_OP_ENGINE_QUIESCING;
    for (i = 0; i < engine->Config.MaxEndpoints; i++) {
        if (engine->Endpoints[i].State == NET_OP_ENDPOINT_OPEN) {
            NetOpCloseEndpointLocked(engine, i);
        }
    }
    NetOpUnlockAndWake(engine);
}

void
NetOpGetStats(
    _In_  NetOpEngine_t* engine,
    _Out_ NetOpStats_t*  statsOut)
{
    NetOpLock(engine);
    // Stats holds only the counters of events. The Live fields come from the
    // counts the engine works with.
    *statsOut = engine->Stats;
    statsOut->LiveOperations = engine->Usage.Operations;
    statsOut->LiveBytes = engine->Usage.Bytes;
    statsOut->LiveDescriptors = engine->Usage.Descriptors;
    statsOut->LiveEndpoints = engine->EndpointCount;
    NetOpUnlock(engine);
}
