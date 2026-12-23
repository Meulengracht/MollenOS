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
 * The stack worker of the runtime also services the ports of the adapter
 * registry, so nothing talks to the drivers before NetworkRuntimeStart. The
 * registry has only one set of hooks. A build with an adapter acceptance suite
 * starts the runtime and leaves NetworkRuntimeConnectAdapters out (see main.c).
 */

#ifndef __NETD_RUNTIME_RUNTIME_H__
#define __NETD_RUNTIME_RUNTIME_H__

#include <os/osdefs.h>
#include "../ifconfig/ifconfig.h"
#include "../stack/api/inet/inet.h"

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
 * unit. The first call also initializes the adapter registry, whose ports the
 * worker services. The stack learns of no adapter until
 * NetworkRuntimeConnectAdapters is called.
 *
 * @return OS_EOK, OS_EEXISTS if already running, or the error of the part that
 *         failed. No stack and no worker stay behind on failure. A registry that
 *         was initialized stays, and a later call uses it.
 */
__EXTERN oserr_t
NetworkRuntimeStart(void);

/**
 * @brief Installs the hooks of the stack in the adapter registry. Every adapter
 * that is present is reported to the stack during this call. Call it after each
 * NetworkRuntimeStart that succeeded.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED while the runtime is not running.
 */
__EXTERN oserr_t
NetworkRuntimeConnectAdapters(void);

/**
 * @brief Shuts the runtime down. Admission stops, queued transmits are
 * cancelled, and the worker runs until every receive buffer is back with its
 * adapter and every accepted transmit has its result. Then the hooks are
 * removed and the stack is freed. docs/threading.md describes the steps.
 * Nobody services the ports of the adapter registry after that, until the
 * runtime is started again.
 *
 * This call waits for the worker for a bounded time. If the worker is not done
 * by then, everything stays in place and the call returns OS_EBUSY. The same
 * happens if the stack cannot be freed after the worker has left, with the
 * hooks already removed. A later call continues where this one stopped. A record is never freed because time
 * has passed. A faulted bridge never becomes idle, so every call then returns
 * OS_EBUSY and logs the fault, until netd restarts.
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
