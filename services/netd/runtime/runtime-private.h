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
 * Private state of the runtime, shared by its source files:
 *
 *   runtime.c    NetworkRuntimeStart and NetworkRuntimeStop: the order in
 *                which the stack, the worker and the hooks are started and
 *                stopped
 *   worker.c     the worker loop: the clock, the end of a pass, the wait for
 *                work and the latency reports
 *   latency.c    the rule that decides when a latency report is due, with a
 *                header of its own (latency.h)
 *   config.c     the fixed limits of the stack and its configuration
 *   adapters.c   the connection to the adapter registry: the backend of the
 *                bridge and the work source for the driver messages
 *   interfaces.c the query for an interface, which other jobs hand to the
 *                worker and wait for
 *
 * protocols.c is in this directory too and has its own header. It says which
 * protocol modules the stack gets.
 *
 * Code outside these files must use runtime.h and never include this header.
 * docs/threading.md describes the worker, the wake event and the stop order.
 */

#ifndef __NETD_RUNTIME_RUNTIME_PRIVATE_H__
#define __NETD_RUNTIME_RUNTIME_PRIVATE_H__

#include "runtime.h"
#include "random.h"
#include "../stack/core/core.h"
#include "../stack/base/util/scheduler.h"
#include "../ifconfig/ifconfig.h"
#include <stdatomic.h>

/**
 * @brief Where the runtime is between NetworkRuntimeStart and the end of
 * NetworkRuntimeStop. The states are passed in this order. The worker reads
 * the state to learn that it must shut down. It is the one that sets
 * NETWORK_RUNTIME_CLOSING and NETWORK_RUNTIME_WORKER_DONE.
 */
enum NetworkRuntimeState {
    NETWORK_RUNTIME_STOPPED = 0,
    NETWORK_RUNTIME_RUNNING,
    // NetworkRuntimeStop asked the worker to shut down, and the worker is
    // draining.
    NETWORK_RUNTIME_STOPPING,
    // The stack is idle. The worker has removed the hooks and closes the ports of
    // the adapter registry.
    NETWORK_RUNTIME_CLOSING,
    // The worker has left its loop.
    NETWORK_RUNTIME_WORKER_DONE,
    // The worker is joined. Only the stack is left to free.
    NETWORK_RUNTIME_WORKER_JOINED
};

/**
 * @brief The one runtime of netd. Core exists from a successful
 * NetworkRuntimeStart until NetworkRuntimeStop has freed it, and so does
 * Inet, the Internet socket layer that the stack holds. The events exist from
 * the first start until netd exits. State is read
 * by the worker and by the thread that starts and stops the runtime, so it is
 * an atomic. LastClock and Random are used by the stack worker once the worker
 * runs.
 */
typedef struct NetworkRuntime {
    NetCore_t*     Core;
    NetInet_t*     Inet;
    NetIfconfig_t* Ifconfig;
    uuid_t         Job;
    // The event set the worker waits on, and the event in it that wakes the
    // worker. The set also holds the client of each port of the adapter
    // registry. Both are -1 until the first start.
    int         EventSet;
    int         Wake;
    atomic_int  State;
    uint64_t    LastClock;
    NetRandom_t Random;
} NetworkRuntime_t;

/**
 * @brief The worker loop. Each round runs a pass, which also reads the messages of
 * the drivers, and then sends the requests to the drivers. When the state says
 * NETWORK_RUNTIME_STOPPING, the round runs the shutdown of the stack in place of
 * the pass, until the stack is idle. The loop then removes the hooks, closes the
 * ports and goes on until they are closed or their time is over. It sets
 * NETWORK_RUNTIME_WORKER_DONE when it ends (worker.c).
 *
 * @param context The runtime.
 * @param cancellationToken Not used.
 */
void
NetworkRuntimeWorkerMain(
    _In_ void* context,
    _In_ void* cancellationToken);

/**
 * @brief Reads the monotonic clock in nanoseconds. A reading that cannot be
 * used gives the last value again, so time never runs backwards. This is the
 * clock of the stack, see NetCoreConfig_t.Now (worker.c).
 *
 * @param context The runtime.
 */
uint64_t
NetworkRuntimeReadClock(
    _In_ void* context);

/**
 * @brief Wakes the worker by signaling its wake event. Any thread may call
 * this. This is the Wake function of the stack, see NetCoreConfig_t.Wake
 * (worker.c).
 *
 * @param context The runtime.
 * @return OS_EOK, or OS_EUNKNOWN if the event could not be signaled.
 */
oserr_t
NetworkRuntimeWakeWorker(
    _In_ void* context);

/**
 * @brief Fills in the configuration of the stack from the fixed limits, with
 * the clock, the wake function and the backend of the runtime (config.c).
 */
void
NetworkRuntimeFillConfig(
    _In_  NetworkRuntime_t* runtime,
    _Out_ NetCoreConfig_t*  configOut);

/**
 * @brief Fills in the backend of the bridge with the functions of the adapter
 * registry (adapters.c).
 */
void
NetworkRuntimeGetBackend(
    _In_  NetworkRuntime_t*   runtime,
    _Out_ NetBridgeBackend_t* backendOut);

/**
 * @brief Fills in the work source that reads the messages of the drivers, with its
 * quota (adapters.c). It reads none while the bridge might have no record for a
 * frame of a full message. The source uses the stack of the runtime, so it can only run once
 * the stack exists.
 */
void
NetworkRuntimeGetAdapterSource(
    _In_  NetworkRuntime_t*     runtime,
    _Out_ NetSchedulerSource_t* sourceOut);

/**
 * @brief Has the worker read an interface and waits for the answer. The runtime
 * must be running. See NetworkRuntimeNextInterface for the parameters and the
 * errors (interfaces.c).
 */
oserr_t
NetworkRuntimeQueryInterface(
    _In_  NetworkRuntime_t*       runtime,
    _In_  uint32_t                afterZone,
    _Out_ NetworkInterfaceInfo_t* infoOut);

#endif //!__NETD_RUNTIME_RUNTIME_PRIVATE_H__
