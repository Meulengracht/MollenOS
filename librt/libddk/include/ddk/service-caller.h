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
 * Check of the caller of a service request. Kept apart from ddk/service.h,
 * because it needs the gracht types and that header must work without them.
 */

#ifndef __DDK_SERVICE_CALLER_H__
#define __DDK_SERVICE_CALLER_H__

#include <gracht/types.h>
#include <os/osdefs.h>

/**
 * @brief Checks whether the transport supplied an authenticated process identity.
 * Services call this before using caller->principal to authorize a request.
 * @param caller Request credentials, or NULL for an unauthenticated transport.
 * @return True for a nonzero kernel-authenticated principal.
 */
static inline bool
ServiceIsAuthenticatedCaller(
    _In_ const struct gracht_security_context* caller)
{
    return caller != NULL &&
           caller->source == GRACHT_SECURITY_KERNEL &&
           caller->principal != 0;
}

/**
 * @brief Checks whether an authenticated caller holds all of the given
 * capabilities (os/types/capabilities.h). The kernel captured them with the
 * message, so they cannot be forged by the caller.
 * @param caller Request credentials, or NULL for an unauthenticated transport.
 * @param capabilities The capabilities the request needs.
 * @return True when the caller is authenticated and holds every one of them.
 */
static inline bool
ServiceCallerHasCapabilities(
    _In_ const struct gracht_security_context* caller,
    _In_ uint32_t                              capabilities)
{
    return ServiceIsAuthenticatedCaller(caller) &&
           (caller->capabilities & capabilities) == capabilities;
}

#endif //!__DDK_SERVICE_CALLER_H__
