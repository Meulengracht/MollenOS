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
 * Starting the runtime installs the hooks of the adapter registry, which has
 * only one set. A build with an adapter acceptance suite therefore does not
 * start the runtime (see main.c).
 */

#ifndef __NETD_RUNTIME_RUNTIME_H__
#define __NETD_RUNTIME_RUNTIME_H__

#include <os/osdefs.h>
#include "../stack/api/inet/inet.h"

/**
 * @brief Creates the stack, installs the registry hooks and starts the stack
 * worker on its own execution unit. The adapter registry must be initialized.
 *
 * @return OS_EOK, OS_EEXISTS if already running, or the error of the part that
 *         failed. Nothing stays installed on failure.
 */
__EXTERN oserr_t
NetworkRuntimeStart(void);

/**
 * @brief Shuts the runtime down. Admission stops, queued transmits are
 * cancelled, and the worker runs until every receive buffer is back with its
 * adapter and every accepted transmit has its result. Then the hooks are
 * removed and the stack is freed. docs/threading.md describes the steps.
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

#endif //!__NETD_RUNTIME_RUNTIME_H__
