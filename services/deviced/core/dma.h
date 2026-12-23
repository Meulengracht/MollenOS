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
 * the lock of the DMA service (the DMA lock) stays held until
 * DmDmaEndHostStart is called on the same thread. Do not call other functions
 * of the DMA service from inside this scope.
 *
 * Lock order: the DMA lock comes first, then the PCI critical section, then the
 * lock of one bus. The DMA service calls the buses with the DMA lock held, to
 * describe, prepare and stop DMA, and they take their own locks there. So call
 * this function without the PCI critical section and without a bus lock, and
 * take those locks inside the scope. A caller that holds one of them already
 * could wait forever for a job that holds the DMA lock and waits for that lock.
 * The device registry lock comes after all of these. A bus that holds its lock
 * may ask the registry whether DMA is in use (DmDeviceDmaInUse).
 *
 * @param host Device ID of the DMA host: the ID that the devices name as HostId
 *             in their DMA descriptions. For a PCI function with devices behind
 *             it, that is the function itself.
 * @return OS_EOK with the lock held. OS_ECANCELLED when the DMA service is not
 *         ready, a stop of the host has been requested or its root device is
 *         being removed. OS_ENOTSUPPORTED when the service is ready and no
 *         device with a DMA route names the host. Otherwise the error of
 *         reading pending kernel events. The lock is not held on failure.
 */
__EXTERN oserr_t
DmDmaBeginHostStart(
    _In_ uuid_t host);

/**
 * @brief Finish a successful DmDmaBeginHostStart. Leave the PCI critical section
 * and release your bus locks first.
 */
__EXTERN void
DmDmaEndHostStart(void);

#endif //!__DEVICED_CORE_DMA_H__
