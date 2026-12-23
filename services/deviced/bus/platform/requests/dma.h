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
 * DMA settings of platform devices. See dma.c.
 */

#ifndef __DEVICED_PLATFORM_REQUESTS_DMA_H__
#define __DEVICED_PLATFORM_REQUESTS_DMA_H__

#include <bus/platform/records.h>

/**
 * @brief Reads a platform device's DMA settings from the device tree before
 * a driver loads or clocks and power are turned on.
 *
 * Takes Bus->Lock itself. Touches no clocks, power, or reset lines. An active
 * registry request must keep context alive for this call.
 *
 * @param context PlatformEntry on a registered bus that is not being removed.
 * @param description Filled in with the DMA ranges, host ID, address limit,
 *                    and cache policy only on success. The host ID is that of
 *                    the device itself for a direct route, and that of the bus
 *                    for a translated one.
 * @return OS_EOK on success, OS_EBUSY if the bus is unregistered or removing
 *         or the device is not registered, or a device tree lookup error.
 */
__EXTERN oserr_t
PlatformDescribeDma(
    _In_  void*               context,
    _Out_ DmDmaDescription_t* description);

/**
 * @brief Checks that a platform device may use DMA now and reads its DMA
 * settings. The device manager has counted a DMA lease on the device before
 * this call. The clocks and power dependencies stay on while the lease is
 * held, because the stop of the device asks DmDeviceDmaInUse.
 *
 * Takes Bus->Lock itself. Answers OS_EBUSY without waiting while a request
 * of the device runs, because the caller (DmDmaBind) holds the DMA lock.
 *
 * @param context Prepared PlatformEntry whose bus stays alive via an active
 *                registry request.
 * @param principal Calling process ID verified by the IPC server (checked
 *                  against the process that prepared the device), or
 *                  UUID_INVALID for a trusted internal call.
 * @param description Filled in with the DMA settings only on success.
 * @return OS_EOK on success, OS_EBUSY while a request of the device runs or
 *         before preparation, or a permission or device tree error.
 */
__EXTERN oserr_t
PlatformPrepareDma(
    _In_  void*                    context,
    _In_  uuid_t                   principal,
    _Out_ struct DmDmaDescription* description);

#endif //!__DEVICED_PLATFORM_REQUESTS_DMA_H__
