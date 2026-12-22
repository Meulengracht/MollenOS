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
 * Takes Bus->Lock itself. Leaves DmaReferences unchanged and touches no
 * clocks, power, or reset lines. An active registry request must keep context
 * alive for this call.
 *
 * @param context PlatformEntry on a registered bus that is not being removed.
 * @param description Filled in with the DMA ranges, host ID, address limit,
 *                    and cache policy only on success. PlatformReleaseDma is
 *                    never called after this query.
 * @return OS_EOK on success, OS_EBUSY if the bus is unregistered or removing,
 *         or a device tree lookup error.
 */
__EXTERN oserr_t
PlatformDescribeDma(
    _In_  void*               context,
    _Out_ DmDmaDescription_t* description);

/**
 * @brief Reads a platform device's DMA settings and increments DmaReferences
 * so clocks and power dependencies stay active while DMA is in use.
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
 *         before preparation, or a permission, device tree, or reference-count
 *         overflow error. Call PlatformReleaseDma once for each
 *         PlatformPrepareDma call that succeeds.
 */
__EXTERN oserr_t
PlatformPrepareDma(
    _In_  void*                    context,
    _In_  uuid_t                   principal,
    _Out_ struct DmDmaDescription* description);

/**
 * @brief Decrements DmaReferences by one without touching hardware.
 * Takes Bus->Lock itself. Call once for every PlatformPrepareDma call that
 * returned OS_EOK. A call when the count is already zero is logged and
 * changes nothing.
 *
 * @param context PlatformEntry from the matching PlatformPrepareDma call.
 */
__EXTERN void
PlatformReleaseDma(
    _In_ void* context);

/**
 * @brief Tell whether DMA grants of a device are still in use. Hold Bus->Lock.
 *
 * @param entry Device to check.
 * @return Nonzero while a PlatformPrepareDma call has no matching
 *         PlatformReleaseDma call yet.
 */
__EXTERN int
PlatformDmaInUse(
    _In_ const struct PlatformEntry* entry);

#endif //!__DEVICED_PLATFORM_REQUESTS_DMA_H__
