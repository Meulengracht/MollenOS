/**
 * Copyright 2026, Philip Meulengracht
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
 * Display protocol
 * - Serves the display contract on a module's Gracht server, and sends its
 *   events. One server per module process, because the generated handlers
 *   have no context of their own.
 */

#ifndef __DISPLAY_PROTOCOL_H__
#define __DISPLAY_PROTOCOL_H__

#include <display/service.h>
#include <gracht/server.h>

/**
 * Reads the identity of a caller from the receive credentials of a message,
 * never from its payload. Endpoint must be message->client, the connection
 * Gracht passes to the disconnect callback. A Vali module uses
 * DisplayAuthenticateVali. The host tests supply their own.
 */
typedef oserr_t (*DisplayAuthenticateFn)(
    _In_  const struct gracht_message* message,
    _Out_ struct DisplayCaller*        callerOut);

/**
 * @brief The event senders for DisplayServiceCreate. They send through the
 * server given to DisplayProtocolAttach, and log a failed send. An event while
 * no server is attached is logged and dropped.
 */
__EXTERN const struct DisplayEventOps*
DisplayProtocolEvents(void);

/**
 * @brief Registers the display contract on the module's server.
 *
 * @param server Server with one receiving link and no parallel workers.
 * @param service The service. It must stay valid until detach.
 * @param authenticate Reads the caller identity of a message.
 * @return OS_EOK, OS_EBUSY when a server is attached already,
 *         OS_EINVALPARAMS without authenticate, or OS_EUNKNOWN when Gracht
 *         refused the registration.
 */
__EXTERN oserr_t
DisplayProtocolAttach(
    _In_ gracht_server_t*       server,
    _In_ struct DisplayService* service,
    _In_ DisplayAuthenticateFn  authenticate);

/**
 * @brief Unregisters the contract. Call it before destroying the service.
 * @return OS_EOK, or OS_ENOENT for a server that is not the attached one.
 */
__EXTERN oserr_t
DisplayProtocolDetach(
    _In_ gracht_server_t* server);

/**
 * @brief The disconnect callback for the module's server. Ends the sessions
 * of the connection through DisplayServiceDisconnect, and logs a failure.
 * The module calls DisplayServiceCollect after backend progress to retry.
 */
__EXTERN void
DisplayProtocolDisconnected(
    _In_ gracht_conn_t client);

/**
 * @brief Reads the caller identity from the Vali kernel's receive
 * credentials: the principal, the connection and the sender's capabilities.
 * @return OS_EOK, or OS_EPERMISSIONS for a message without kernel
 *         credentials. Always OS_EPERMISSIONS outside Vali.
 */
__EXTERN oserr_t
DisplayAuthenticateVali(
    _In_  const struct gracht_message* message,
    _Out_ struct DisplayCaller*        callerOut);

/**
 * @brief The control check of the display-control capability, for
 * DisplayServiceCreate. It allows a caller whose Capabilities hold
 * CAPABILITY_DISPLAY_CONTROL, and answers OS_EPERMISSIONS to any other
 * caller. A process gets the capability from its manifest.
 *
 * The check trusts DisplayCaller.Capabilities, so the module must attach the
 * contract with DisplayAuthenticateVali, which reads them from the kernel.
 *
 * @return The check. It has no context and stays valid for the whole run.
 */
__EXTERN const struct DisplayControlCheck*
DisplayCapabilityControlCheck(void);

#endif //!__DISPLAY_PROTOCOL_H__
