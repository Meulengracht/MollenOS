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
 * The dependency plan that every platform device keeps. See plan.c.
 */

#ifndef __DEVICED_PLATFORM_LIFECYCLE_PLAN_H__
#define __DEVICED_PLATFORM_LIFECYCLE_PLAN_H__

#include <bus/platform/records.h>

/**
 * @brief Decode the dependency plan of a device and keep it on the device.
 * Needs no lock. The bus is still being created.
 * Sets Plan, PlanCount and PlanStatus. A plan that does not decode is not a
 * failure of this call: PlanStatus keeps the decoding error, and nothing is
 * logged. PlatformPlanRequire reports the reason once a driver needs the plan.
 *
 * @param entry Device without a stored plan. Its Bus and Firmware are set.
 * @return OS_EOK, or OS_EOOM when the plan could not be stored. PlanStatus is
 *         OS_EOOM as well then.
 */
__EXTERN oserr_t
PlatformPlanCollect(
    _InOut_ struct PlatformEntry* entry);

/**
 * @brief Free the stored plan of a device. The device has an empty plan
 * afterwards. Needs no lock. No request may reach the device any more. Nothing happens for a device without a stored plan.
 *
 * @param entry Device whose plan is freed. No prepared dependency may refer
 *              to the plan any more.
 */
__EXTERN void
PlatformPlanFree(
    _InOut_ struct PlatformEntry* entry);

/**
 * @brief Check that a device has a plan, for a request of the device's driver.
 * Needs no lock. The plan does not change after collection.
 * When the plan did not decode, the firmware decoder runs once more, only to
 * log why. The first decode was quiet, so nothing has said it yet.
 *
 * @param entry Device whose plan the caller is about to read.
 * @return OS_EOK when Plan and PlanCount are valid, or the decoding error.
 */
__EXTERN oserr_t
PlatformPlanRequire(
    _In_ const struct PlatformEntry* entry);

/**
 * @brief Decide whether one plan entry of a device's own node is the one a
 * request names. Called for the own entries in plan order.
 *
 * @param dependency Plan entry whose Consumer is the device's own node.
 * @param context The context given to PlatformPlanFindOwn.
 * @return Nonzero for the entry that is searched for.
 */
typedef int (*PlatformPlanMatchFn)(
    _In_ const struct FdtPlatformDependency* dependency,
    _In_ void*                               context);

/**
 * @brief Find an entry of the device's own node in its dependency plan, for
 * a request of the device's driver. Needs no lock. Entries that come from parent buses or
 * linked nodes are skipped, because they are not the driver's to control.
 * Logs an ERROR when the plan did not decode.
 *
 * @param entry Device whose plan is searched.
 * @param match Called for each own entry, in plan order, until it matches.
 * @param context Passed to match.
 * @param index Receives the plan index of the matching entry.
 * @return OS_EOK, OS_ENOENT when no own entry matches, or the decoding error
 *         of the plan.
 */
__EXTERN oserr_t
PlatformPlanFindOwn(
    _In_  const struct PlatformEntry* entry,
    _In_  PlatformPlanMatchFn         match,
    _In_  void*                       context,
    _Out_ uint32_t*                   index);

#endif //!__DEVICED_PLATFORM_LIFECYCLE_PLAN_H__
