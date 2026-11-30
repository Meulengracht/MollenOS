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
 * The stage requests of a platform device: DevicePrepare, DeviceStart and
 * DeviceStop. See prepare.c.
 */

#ifndef __DEVICED_PLATFORM_REQUESTS_PREPARE_H__
#define __DEVICED_PLATFORM_REQUESTS_PREPARE_H__

#include <bus/platform/records.h>

/**
 * @brief Prepare, start or stop a device for its verified driver process.
 * Repeating a completed stage succeeds without requesting resources again.
 * Needs the dependency lock as well as Bus->Lock.
 *
 * @param entry Native device.
 * @param principal Verified nonzero process identity.
 * @param stage Stop requires a halted engine, and interrupts and DMA that are
 *              no longer in use.
 * @return OS_EOK, OS_EBUSY while interrupts or DMA are still in use, or the
 *         error of an owner or of validation. A dependency whose release fails
 *         keeps its token for retry.
 */
__EXTERN oserr_t
PlatformDeviceSetStage(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    enum DeviceStage      stage);

/**
 * @brief Check whether device setup or interrupt allocations prevent removal.
 *
 * @param entry Device to check.
 * @return Nonzero while device setup state or interrupt allocations exist.
 */
__EXTERN int
PlatformIsRuntimeBusy(
    _In_ const struct PlatformEntry* entry);

/**
 * @brief Release a device's dependencies and supply choices because the
 * device leaves the registry, for example when its driver never called
 * DeviceStop. A device that still has DMA or interrupt users keeps its
 * dependencies, and the bus stays busy.
 * Needs the dependency lock as well as Bus->Lock.
 *
 * @param entry Device that is going away.
 */
__EXTERN void
PlatformPreparationEnd(
    _InOut_ struct PlatformEntry* entry);

#endif //!__DEVICED_PLATFORM_REQUESTS_PREPARE_H__
