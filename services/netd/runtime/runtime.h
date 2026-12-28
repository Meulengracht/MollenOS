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
 * Runtime of the stack worker: connects the worker to the adapter registry,
 * supplies the monotonic clock and decides when the worker sleeps.
 *
 * The stack worker of the runtime also talks to the drivers of the adapter
 * registry, so nothing talks to the drivers before NetworkRuntimeStart. While the
 * worker runs, only the worker calls the registry. Another thread hands it a
 * function with NetworkRuntimeCallWorker.
 *
 * The registry has only one set of hooks. A build with an adapter acceptance suite
 * needs them for the suite, so it starts the stack without adapters (see main.c).
 */

#ifndef __NETD_RUNTIME_RUNTIME_H__
#define __NETD_RUNTIME_RUNTIME_H__

#include <os/osdefs.h>
#include "../ifconfig/ifconfig.h"
#include "../stack/api/inet/inet.h"
#include "../stack/core/command.h"

/**
 * @brief One interface and its configuration, as they were at Time.
 */
typedef struct NetworkInterfaceInfo {
    NetInterface_t         Interface;
    NetIfconfigInterface_t Config;
    // The stack clock in nanoseconds when the values were read. The times of
    // the lease in Config are on the same clock.
    uint64_t               Time;
} NetworkInterfaceInfo_t;

/**
 * @brief Creates the stack and starts the stack worker on its own execution
 * unit. The first call also initializes the adapter registry, whose drivers the
 * worker talks to.
 *
 * The hooks of the stack are installed in the registry before the worker starts.
 * An adapter that is present by then, which only happens in a later start, is
 * reported to the stack during this call.
 *
 * @param connectAdapters true to install the hooks of the stack. With false the
 *        worker still talks to the drivers, but the stack gets no interface, and
 *        the hooks are free for an acceptance suite.
 * @return OS_EOK, OS_EEXISTS if already running, or the error of the part that
 *         failed. No stack, no hooks and no worker stay behind on failure. A
 *         registry that was initialized stays, and a later call uses it.
 */
__EXTERN oserr_t
NetworkRuntimeStart(
    _In_ bool connectAdapters);

/**
 * @brief Has the stack worker run a function. Every call of the adapter registry
 * from another thread goes this way. The call does not wait for the function. Any
 * thread may call it until NetworkRuntimeStop is called.
 *
 * The functions run one at a time, in the order in which they were handed over,
 * between other work of a pass. The requests to the drivers that a function leaves
 * behind are sent at the end of that pass. A function must not block, and it frees
 * its context itself if that was allocated. Its return value is only traced.
 *
 * @param function Function to run. It gets the stack and context.
 * @param context Passed unchanged. The function runs later, so this must not point
 *        to the stack of a caller that goes on.
 * @return OS_EOK if the function will run. It then runs in every case, also when
 *         the stack shuts down. On any other result it never runs, and the caller
 *         keeps context: OS_ENOTSUPPORTED while the runtime is not running,
 *         OS_EBUSY for a full command queue, OS_ENOTCONNECTED for a stack that is
 *         shutting down, or OS_EINVALPARAMS for a missing function. The caller
 *         logs a refusal, as it knows what is lost.
 */
__EXTERN oserr_t
NetworkRuntimeCallWorker(
    _In_ NetCommandFunction_t function,
    _In_ void*                context);

/**
 * @brief Shuts the runtime down. Admission stops, queued transmits are
 * cancelled, and the worker runs until every receive buffer is back with its
 * adapter and every accepted transmit has its result. Then the worker removes the
 * hooks, closes the session of every port and leaves, and the stack is freed.
 * docs/threading.md describes the steps. Nobody talks to the drivers after that,
 * until the runtime is started again. A port that was closed stays closed until its
 * driver is announced again.
 *
 * This call waits for the worker for a bounded time. If the worker is not done
 * by then, everything stays in place and the call returns OS_EBUSY. The same
 * happens if the stack cannot be freed after the worker has left, with the
 * hooks already removed and the ports closed. A later call continues where this one
 * stopped. A record is never freed because time has passed.
 *
 * A faulted bridge can keep records forever. Every call then returns OS_EBUSY and
 * logs the fault, while the worker goes on serving the drivers with the ports open.
 * If the missing results still come, a later call finishes the stop.
 *
 * @return OS_EOK, OS_ENOENT if not running, OS_EBUSY as described above, or
 *         OS_EUNKNOWN if waiting for the worker failed.
 */
__EXTERN oserr_t
NetworkRuntimeStop(void);

/**
 * @brief Gives the Internet socket layer of the running stack, for the socket
 * manager (see inet/inet.h). Call it after NetworkRuntimeStart succeeded, on
 * the thread that started the runtime or after it.
 *
 * @return The layer, or NULL while the runtime is not running. The layer
 *         stays valid until NetworkRuntimeStop frees the stack.
 */
__EXTERN NetInet_t*
NetworkRuntimeGetInet(void);

/**
 * @brief Gets the interface with the lowest zone above afterZone (see
 * NetIfconfigNextInterface). The stack worker reads the values, and the call
 * waits for it for at most 5 seconds. Any job may call this except the stack
 * worker. The wait stops only the calling job.
 *
 * @param infoOut Receives the interface. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_ENOENT if no
 *         interface has a higher zone, OS_ENOTSUPPORTED while the runtime is
 *         not running, OS_EOOM, OS_ETIMEOUT if the worker did not answer in
 *         time, OS_EUNKNOWN if the clock could not be read, or the error of
 *         NetCoreSubmit: OS_EBUSY for a full command queue and
 *         OS_ENOTCONNECTED for a stack that is shutting down.
 */
__EXTERN oserr_t
NetworkRuntimeNextInterface(
    _In_  uint32_t                afterZone,
    _Out_ NetworkInterfaceInfo_t* infoOut);

#endif //!__NETD_RUNTIME_RUNTIME_H__
