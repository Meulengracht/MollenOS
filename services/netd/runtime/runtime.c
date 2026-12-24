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
 * NetworkRuntimeStart and NetworkRuntimeStop: the order in which the stack,
 * the worker and the hooks are started and stopped.
 */

#include "runtime-private.h"
#include "protocols.h"
#include "../adapters/registry/registry.h"
#include <ddk/utils.h>
#include <event.h>
#include <io.h>
#include <ioset.h>
#include <os/usched/job.h>
#include <threads.h>

// How long one call of NetworkRuntimeStop waits for the worker to finish. The worker
// itself never gives up. It keeps draining until the adapter has given
// everything back, so a late completion always finds its consumer.
#ifndef __STOP_TIMEOUT_NANOSECONDS
#define __STOP_TIMEOUT_NANOSECONDS 5000000000ULL
#endif
#define __STOP_POLL_NANOSECONDS    10000000ULL

// The one runtime of netd. See NetworkRuntime_t.
static NetworkRuntime_t g_runtime = {
    .EventSet = -1,
    .Wake = -1,
    .State = NETWORK_RUNTIME_STOPPED
};

// Adds the protocol modules of the stack and creates the interface
// configuration layer on top of the control module and UDP.
static oserr_t
__AddModules(
    _In_ NetworkRuntime_t* runtime)
{
    NetProtocolModules_t modules;
    oserr_t              oserr;

    oserr = NetProtocolsAdd(runtime->Core, &modules);
    if (oserr != OS_EOK) {
        ERROR("NET-RUNTIME: failed to add the protocol modules: %u", oserr);
        return oserr;
    }
    runtime->Inet = modules.Inet;

    oserr = NetIfconfigCreate(modules.Control, modules.Udp, &runtime->Ifconfig);
    if (oserr != OS_EOK) {
        ERROR("NET-RUNTIME: failed to create interface configuration: %u", oserr);
        return oserr;
    }
    return OS_EOK;
}

// Frees a stack whose worker never ran, with the modules it holds, if a stack
// was created. Nothing was handed out yet, so a refusal means a defect and is
// logged. ifconfig is freed only after NetCoreDestroy succeeds so no control
// hook or UDP callback can run after the free.
static void
__DestroyUnstartedCore(
    _In_ NetworkRuntime_t* runtime)
{
    oserr_t oserr;

    if (runtime->Core == NULL) {
        return;
    }

    oserr = NetCoreDestroy(runtime->Core);
    if (oserr != OS_EOK) {
        ERROR("NET-RUNTIME: destroying a stack that never ran failed: %u", oserr);
        return;
    }
    NetIfconfigDestroy(runtime->Ifconfig);
    runtime->Ifconfig = NULL;
    runtime->Core = NULL;
    runtime->Inet = NULL;
}

// Closes the event set and the wake event of the worker, if they exist.
static void
__CloseEvents(
    _In_ NetworkRuntime_t* runtime)
{
    if (runtime->EventSet >= 0) {
        close(runtime->EventSet);
        runtime->EventSet = -1;
    }
    if (runtime->Wake >= 0) {
        close(runtime->Wake);
        runtime->Wake = -1;
    }
}

/**
 * Starting the runtime.
 */

// Creates the event set the worker waits on and the wake event in it. On
// failure the caller closes what was created (__CloseEvents). The registry adds
// the clients of the ports to the set later.
static oserr_t
__CreateEvents(
    _In_ NetworkRuntime_t* runtime)
{
    runtime->EventSet = ioset(0);
    if (runtime->EventSet < 0) {
        ERROR("NET-RUNTIME: failed to create the event set of the stack worker");
        return OS_EUNKNOWN;
    }

    runtime->Wake = eventd(0, EVT_RESET_EVENT);
    if (runtime->Wake < 0) {
        ERROR("NET-RUNTIME: failed to create the wake event of the stack worker");
        return OS_EUNKNOWN;
    }

    if (ioset_ctrl(runtime->EventSet, IOSET_ADD, runtime->Wake,
                   &(struct ioset_event) { .events = IOSETSYN, .data.iod = runtime->Wake }) < 0) {
        ERROR("NET-RUNTIME: failed to add the wake event of the stack worker to its event set");
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Creates the events of the worker and gives them to the adapter registry. Only
// the first start does this. From then on the registry and its ports use both
// descriptors, so they stay open until netd exits, and a later start of the
// runtime uses the same ones. A failure leaves nothing open.
static oserr_t
__PrepareEvents(
    _In_ NetworkRuntime_t* runtime)
{
    oserr_t oserr;

    if (runtime->EventSet >= 0) {
        return OS_EOK;
    }

    oserr = __CreateEvents(runtime);
    if (oserr != OS_EOK) {
        __CloseEvents(runtime);
        return oserr;
    }

    oserr = NetworkAdapterRegistryInitialize(runtime->EventSet, runtime->Wake);
    if (oserr != OS_EOK) {
        ERROR("NET-RUNTIME: failed to initialize the adapter registry: %u", oserr);
        __CloseEvents(runtime);
        return oserr;
    }
    return OS_EOK;
}

// Creates the stack and adds its modules. The worker has not started, so the
// modules can be added from here. On failure the caller frees the stack
// (__DestroyUnstartedCore).
static oserr_t
__CreateStack(
    _In_ NetworkRuntime_t* runtime)
{
    NetCoreConfig_t config;
    oserr_t         oserr;

    NetworkRuntimeFillConfig(runtime, &config);
    oserr = NetCoreCreate(&config, &runtime->Core);
    if (oserr != OS_EOK) {
        ERROR("NET-RUNTIME: failed to create the stack: %u", oserr);
        return oserr;
    }
    return __AddModules(runtime);
}

// Queues the worker as a detached job, so it gets an execution unit of its
// own. The worker runs passes in every state but NETWORK_RUNTIME_STOPPING, so
// it can start before the state says NETWORK_RUNTIME_RUNNING.
static oserr_t
__StartWorker(
    _In_ NetworkRuntime_t* runtime)
{
    struct usched_job_parameters parameters;

    usched_job_parameters_init(&parameters);
    parameters.detached = true;
    runtime->Job = usched_job_queue3(NetworkRuntimeWorkerMain, runtime, &parameters);
    if (runtime->Job == UUID_INVALID) {
        ERROR("NET-RUNTIME: failed to start the stack worker");
        return OS_EOOM;
    }
    return OS_EOK;
}

oserr_t
NetworkRuntimeStart(void)
{
    NetworkRuntime_t* runtime = &g_runtime;
    oserr_t           oserr;

    if (atomic_load(&runtime->State) != NETWORK_RUNTIME_STOPPED) {
        return OS_EEXISTS;
    }

    // The registry comes before the worker, which talks to its drivers.
    oserr = __PrepareEvents(runtime);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Each of these steps can fail. A failure goes to one exit, which frees the
    // stack. The events stay for the next start.
    oserr = __CreateStack(runtime);
    if (oserr != OS_EOK) {
        goto failed;
    }

    oserr = __StartWorker(runtime);
    if (oserr != OS_EOK) {
        goto failed;
    }

    atomic_store(&runtime->State, NETWORK_RUNTIME_RUNNING);
    return OS_EOK;

failed:
    // The worker never ran, so nothing outside this function has seen the stack.
    __DestroyUnstartedCore(runtime);
    return oserr;
}

oserr_t
NetworkRuntimeConnectAdapters(void)
{
    NetworkRuntime_t*             runtime = &g_runtime;
    NetworkAdapterRegistryHooks_t hooks;

    // Core is written before the state says RUNNING. The hook side therefore
    // only sees a stack whose worker runs.
    if (atomic_load(&runtime->State) != NETWORK_RUNTIME_RUNNING) {
        ERROR("NET-RUNTIME: the adapters cannot be connected, the stack is not running");
        return OS_ENOTSUPPORTED;
    }

    // This reports every adapter that is present, through hooks that run on
    // this job.
    NetBridgeGetAdapterHooks(NetCoreGetBridge(runtime->Core), &hooks);
    NetworkAdapterRegistrySetHooks(&hooks);
    return OS_EOK;
}

/**
 * Stopping the runtime.
 */

// Asks the worker to drain and waits for it, for a bounded time. The worker
// keeps running until the stack is idle. The hooks stay installed meanwhile,
// so the results of work that the adapter already has can still arrive. A
// repeated call finds a later state and does not wait again.
//
// Returns OS_EOK once the worker no longer drains, or OS_EBUSY if the time is
// up. The runtime then stays in its stopping state with everything in place.
static oserr_t
__WaitForDrain(
    _In_ NetworkRuntime_t* runtime)
{
    uint64_t waited = 0;
    int      expected = NETWORK_RUNTIME_RUNNING;

    // Only a running runtime moves to STOPPING. A later state is kept.
    (void)atomic_compare_exchange_strong(&runtime->State, &expected, NETWORK_RUNTIME_STOPPING);

    // A failed wake-up is found by the bounded wait of the worker.
    (void)NetworkRuntimeWakeWorker(runtime);
    while (atomic_load(&runtime->State) == NETWORK_RUNTIME_STOPPING) {
        if (waited >= __STOP_TIMEOUT_NANOSECONDS) {
            // A faulted bridge keeps the records it could not account for, so
            // the stack never becomes idle and waiting longer does not help.
            if (NetBridgeIsFaulted(NetCoreGetBridge(runtime->Core))) {
                ERROR("NET-RUNTIME: the bridge is faulted and keeps its records, the stack cannot be freed");
            } else {
                WARNING("NET-RUNTIME: shutdown is waiting for the adapter, the worker keeps draining");
            }
            return OS_EBUSY;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = __STOP_POLL_NANOSECONDS }, NULL);
        waited += __STOP_POLL_NANOSECONDS;
    }
    return OS_EOK;
}

// Joins a worker that has drained and removes the hooks. Does nothing in any
// other state. SetHooks takes the registry lock, which waits for a hook that
// is running right now. The stack was idle when the worker left, so no hook
// has anything left to publish or to wait for.
static oserr_t
__JoinAndUnhook(
    _In_ NetworkRuntime_t* runtime)
{
    int exitCode;

    if (atomic_load(&runtime->State) != NETWORK_RUNTIME_DRAINED) {
        return OS_EOK;
    }

    if (usched_job_join(runtime->Job, &exitCode) != 0) {
        ERROR("NET-RUNTIME: waiting for the stack worker failed");
        return OS_EUNKNOWN;
    }

    NetworkAdapterRegistrySetHooks(NULL);
    atomic_store(&runtime->State, NETWORK_RUNTIME_UNHOOKED);
    return OS_EOK;
}

// Frees the stack once the worker and the hooks are gone. A stack that cannot
// be freed stays as it is, and a later call tries again. The events stay open,
// see __PrepareEvents.
static oserr_t
__FreeStack(
    _In_ NetworkRuntime_t* runtime)
{
    oserr_t oserr;

    oserr = NetCoreDestroy(runtime->Core);
    if (oserr != OS_EOK) {
        ERROR("NET-RUNTIME: the stack still holds records after a clean shutdown: %u", oserr);
        return OS_EBUSY;
    }
    NetIfconfigDestroy(runtime->Ifconfig);
    runtime->Ifconfig = NULL;
    runtime->Core = NULL;
    runtime->Inet = NULL;
    atomic_store(&runtime->State, NETWORK_RUNTIME_STOPPED);
    return OS_EOK;
}

oserr_t
NetworkRuntimeStop(void)
{
    NetworkRuntime_t* runtime = &g_runtime;
    oserr_t           oserr;

    if (atomic_load(&runtime->State) == NETWORK_RUNTIME_STOPPED) {
        return OS_ENOENT;
    }

    // The steps follow the states of the runtime. Each one continues from the
    // state an earlier call left behind.
    oserr = __WaitForDrain(runtime);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __JoinAndUnhook(runtime);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return __FreeStack(runtime);
}

NetInet_t*
NetworkRuntimeGetInet(void)
{
    // Inet is written before the state says RUNNING, and the state is read
    // first, so a running runtime always shows its layer.
    if (atomic_load(&g_runtime.State) != NETWORK_RUNTIME_RUNNING) {
        return NULL;
    }
    return g_runtime.Inet;
}

oserr_t
NetworkRuntimeNextInterface(
    _In_  uint32_t                afterZone,
    _Out_ NetworkInterfaceInfo_t* infoOut)
{
    if (infoOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // Core and Ifconfig are written before the state says RUNNING, as Inet is.
    if (atomic_load(&g_runtime.State) != NETWORK_RUNTIME_RUNNING) {
        return OS_ENOTSUPPORTED;
    }
    return NetworkRuntimeQueryInterface(&g_runtime, afterZone, infoOut);
}
