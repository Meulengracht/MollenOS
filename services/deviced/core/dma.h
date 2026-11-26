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
 * The part of the DMA service that code outside core/ calls: startup of the
 * service, and the scope a bus opens while it starts hardware shared by the
 * devices of one host. The rest of the DMA service is declared in
 * dma-private.h and is for the files in core/ only.
 */

#ifndef __DEVICED_CORE_DMA_H__
#define __DEVICED_CORE_DMA_H__

#include <os/osdefs.h>

/**
 * @brief Set up the DMA manager and its event subscription. Call before device discovery.
 */
__EXTERN oserr_t
DmDmaInitialize(void);

/**
 * @brief Start shared hardware for a host without racing against recovery.
 * Recovery is the part of the DMA service that stops a host after a DMA fault.
 * DmPublicationPrepareDma must have finished for the host's devices. On success
 * the lock of the DMA service stays held until DmDmaEndHostStart is called on
 * the same thread. Take bus locks only inside this scope. Do not call other
 * functions of the DMA service from inside it.
 *
 * @param host Device ID of the host's root device.
 * @return OS_EOK with the lock held, OS_ECANCELLED when the DMA service is not
 *         ready, the host is unknown, a stop of the host has been requested or
 *         its root device is being removed, or the error of reading pending
 *         kernel events. The lock is not held on failure.
 */
__EXTERN oserr_t
DmDmaBeginHostStart(
    _In_ uuid_t host);

/** @brief Finish a successful DmDmaBeginHostStart. Release your bus locks first. */
__EXTERN void
DmDmaEndHostStart(void);

#endif //!__DEVICED_CORE_DMA_H__
