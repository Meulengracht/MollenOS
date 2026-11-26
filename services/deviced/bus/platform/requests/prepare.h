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
 * Preparation of a platform device for its driver: DevicePrepare, DeviceStart
 * and DeviceStop, and the clocks and supplies a prepared device holds.
 */

#ifndef __DEVICED_PLATFORM_REQUESTS_PREPARE_H__
#define __DEVICED_PLATFORM_REQUESTS_PREPARE_H__

#include <bus/platform/records.h>

/**
 * @brief Prepare, start or stop a device for its verified driver process.
 * Repeating a completed stage succeeds without requesting resources again.
 *
 * @param entry Native device. The caller must hold Bus->Lock.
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
 * @brief Check whether all device dependencies are ready.
 *
 * @param entry Device to check. The caller must hold Bus->Lock.
 * @return Nonzero when preparation completed successfully.
 */
__EXTERN int
PlatformIsPrepared(
    _In_ const struct PlatformEntry* entry);

/**
 * @brief Check whether a device completed preparation for one process.
 *
 * @param entry Device to check. The caller must hold Bus->Lock.
 * @param principal Process that must have prepared the device.
 * @return Nonzero when preparation completed for principal.
 */
__EXTERN int
PlatformIsPreparedBy(
    _In_ const struct PlatformEntry* entry,
    _In_ uuid_t                      principal);

/**
 * @brief Check that a device is prepared by one process, for a request that
 * needs it. Logs one line that names the request when it is not.
 *
 * @param entry Device to check. The caller must hold Bus->Lock.
 * @param principal Process that must have prepared the device.
 * @param request Short name of the request, for the log line.
 * @return OS_EOK, OS_EBUSY before preparation, or OS_EPERMISSIONS when another
 *         process prepared the device.
 */
__EXTERN oserr_t
PlatformRequirePreparedBy(
    _In_ const struct PlatformEntry* entry,
    _In_ uuid_t                      principal,
    _In_ const char*                 request);

/**
 * @brief Check whether device setup or interrupt allocations prevent removal.
 *
 * @param entry Device to check. The caller must hold Bus->Lock.
 * @return Nonzero while device setup state or interrupt allocations exist.
 */
__EXTERN int
PlatformIsRuntimeBusy(
    _In_ const struct PlatformEntry* entry);

/**
 * @brief Release a device's dependencies and supply choices because the
 * device leaves the registry, for example when its driver never called
 * DeviceStop. A device that still has DMA or interrupt users keeps its
 * dependencies, and the bus stays busy. The caller must hold Bus->Lock.
 *
 * @param entry Device that is going away.
 */
__EXTERN void
PlatformPreparationEndLocked(
    _InOut_ struct PlatformEntry* entry);

/**
 * @brief Read the rate of one prepared clock dependency of a device.
 * The caller must hold Bus->Lock. The four functions below share these rules:
 * index is the entry's position in the device's dependency plan, as returned
 * by FdtPlatformDependencies. The device must be prepared by principal.
 *
 * @return OS_EOK, OS_EBUSY before preparation, OS_EPERMISSIONS for another
 *         principal, OS_EINVALPARAMS for an index of another kind,
 *         OS_ENOTSUPPORTED for a fixed entry or an owner that leaves the
 *         operation NULL, or the owner's error.
 */
__EXTERN oserr_t
PlatformPreparedClockRate(
    _In_  struct PlatformEntry* entry,
    _In_  uuid_t                principal,
    _In_  uint32_t              index,
    _Out_ uint64_t*             rate);

/**
 * @brief Switch one prepared supply dependency of a device on or off.
 * Same rules as PlatformPreparedClockRate.
 */
__EXTERN oserr_t
PlatformPreparedSupplySwitch(
    _In_ struct PlatformEntry* entry,
    _In_ uuid_t                principal,
    _In_ uint32_t              index,
    _In_ int                   enable);

/**
 * @brief Read the voltage of one prepared supply dependency of a device.
 * Same rules as PlatformPreparedClockRate.
 */
__EXTERN oserr_t
PlatformPreparedSupplyVoltage(
    _In_  struct PlatformEntry* entry,
    _In_  uuid_t                principal,
    _In_  uint32_t              index,
    _Out_ uint32_t*             microvolts);

/**
 * @brief Set the voltage range of one prepared supply dependency of a device.
 * Same rules as PlatformPreparedClockRate. OS_EINVALPARAMS for an empty range.
 */
__EXTERN oserr_t
PlatformPreparedSupplySetVoltage(
    _In_ struct PlatformEntry* entry,
    _In_ uuid_t                principal,
    _In_ uint32_t              index,
    _In_ uint32_t              minimum,
    _In_ uint32_t              maximum);

#endif //!__DEVICED_PLATFORM_REQUESTS_PREPARE_H__
