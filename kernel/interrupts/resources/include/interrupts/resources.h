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
 * Internal interface for validating, mapping, and releasing user fast-handler
 * resources and querying the calling process identity.
 */

#ifndef __VALI_interrupts_H__
#define __VALI_interrupts_H__

#include <os/types/interrupt.h>

/**
 * @brief Return the process identity shared by all of the caller's threads.
 *
 * @return Process security-context handle, or UUID_INVALID without a context.
 */
KERNELAPI uuid_t KERNELABI
InterruptCurrentOwner(void);

/**
 * @brief Checks a copied handler resource description before mapping it.
 *
 * @param resources Description of the handler and its resources.
 * @return OS_EOK if valid, or OS_EINVALPARAMS.
 */
oserr_t
InterruptValidateResources(
    _In_ InterruptResourceTable_t* resources);

/**
 * @brief Maps a fast handler and its resources for use during interrupts.
 *
 * A nonzero event handle must be accessible to the current process and have
 * type HandleTypeUserEvent. Keeps a kernel reference until resources are
 * released.
 *
 * @param id          Binding identity for diagnostics.
 * @param source      Handler resources in the current process.
 * @param destination Zeroed table that records each mapping and event reference.
 * @return OS_EOK on success, or an error. Failed cleanup leaves remaining
 *         mappings recorded in destination for retry.
 */
oserr_t
InterruptResolveResources(
    _In_    uuid_t                    id,
    _In_    InterruptResourceTable_t* source,
    _InOut_ InterruptResourceTable_t* destination);

/**
 * @brief Drops the kernel reference on a bound user event handle, if present.
 *
 * @param resources Resource table whose HandleResource should be released.
 */
void
InterruptReleaseEvent(
    _InOut_ InterruptResourceTable_t* resources);

/**
 * @brief Releases mappings and the event reference after handlers have stopped
 * and finished running.
 *
 * @param id        Binding identity for diagnostics.
 * @param resources Mappings to release. Failed releases stay recorded for retry.
 * @return OS_EOK when all mappings are gone, or a retryable cleanup error.
 */
oserr_t
InterruptReleaseResources(
    _In_    uuid_t                    id,
    _InOut_ InterruptResourceTable_t* resources);

#endif //!__VALI_interrupts_H__
