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
 * What the platform bus adds to the dependency requests of its devices, and
 * the release of a device's dependencies when it goes away. See prepare.c.
 */

#ifndef __DEVICED_PLATFORM_REQUESTS_PREPARE_H__
#define __DEVICED_PLATFORM_REQUESTS_PREPARE_H__

#include <dependency/consumer/consumer.h>

#include <bus/platform/records.h>

/**
 * @brief Fill in what the platform bus adds to the dependency requests of a
 * device, for DmConsumerRequest:
 * - A stop, or a prepare that first releases an earlier preparation, is
 *   refused with OS_EBUSY while DMA or an interrupt still uses the device.
 * - A device may work as a controller of every kind that a device of the
 *   firmware tree can have.
 * - After a controller enable, the waiting devices of the bus are checked
 *   (PlatformWaitingReleaseCallback, which takes Bus->Lock and the
 *   dependency lock itself).
 * Needs no lock.
 *
 * @param entry Native device. It must outlive the use of rules.
 * @param rules Receives the rules.
 */
__EXTERN void
PlatformRequestRules(
    _In_  struct PlatformEntry*          entry,
    _Out_ struct DmConsumerRequestRules* rules);

/**
 * @brief Check whether device setup or interrupt allocations prevent removal.
 * Needs the dependency lock as well as Bus->Lock, and the device must be idle
 * (PlatformBusDestroy checks that first).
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
 * DeviceStop, or because the process of its driver has ended. A device that
 * still has DMA or interrupt users keeps its dependencies, and the bus stays
 * busy.
 * Call with the device marked busy by the release (__PlatformRelease) or by
 * the cleanup after its driver (__PlatformDriverLost), and without Bus->Lock
 * and the dependency lock: the release of a dependency may
 * send requests to controller drivers. Takes Bus->Lock itself for the check
 * of the DMA and interrupt users.
 *
 * @param entry Device that is going away.
 */
__EXTERN void
PlatformPreparationEnd(
    _InOut_ struct PlatformEntry* entry);

#endif //!__DEVICED_PLATFORM_REQUESTS_PREPARE_H__
