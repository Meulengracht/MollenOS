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
 * Supply owners for standard Device Tree regulator nodes ("regulator-fixed"
 * and "regulator-gpio"). See regulator.c.
 */

#ifndef __DEVICED_DEPENDENCY_OWNERS_REGULATOR_H__
#define __DEVICED_DEPENDENCY_OWNERS_REGULATOR_H__

#include <firmware/tree/tree.h>

struct DmRegulator;

/**
 * @brief List of regulator owners registered for one firmware tree.
 * Protected by the dependency lock.
 */
struct DmRegulatorList {
    struct DmRegulator* Head;
};

/**
 * @brief Register a supply owner for every supported "regulator-fixed" and
 * "regulator-gpio" node in tree. An unsupported regulator is logged and gets
 * no owner. Takes the dependency lock itself once for each registration.
 *
 * @param tree Firmware tree to scan.
 * @param list Receives the registered regulator owners.
 * @return OS_EOK, or OS_EOOM when an owner could not be allocated. The
 *         owners registered so far stay in list for DmRegulatorsRemove.
 */
__EXTERN oserr_t
DmRegulatorsRegister(
    _In_    struct FdtTree*         tree,
    _InOut_ struct DmRegulatorList* list);

/**
 * @brief Unregister and free every regulator owner in list.
 * Expects the dependency lock to be held.
 *
 * @param list Regulator owners to remove.
 * @return OS_EOK, or OS_EBUSY while a device still holds a regulator. Nothing
 *         is removed in that case.
 */
__EXTERN oserr_t
DmRegulatorsRemove(
    _InOut_ struct DmRegulatorList* list);

#endif //!__DEVICED_DEPENDENCY_OWNERS_REGULATOR_H__
