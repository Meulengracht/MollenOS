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
#include <os/usched/mutex.h>

struct DmRegulator;

/**
 * @brief List of regulator owners registered for one firmware tree: the
 * regulators one bus registers together. The dependency lock protects the
 * list itself. OperationLock is held across one operation on any regulator
 * of the list, its GPIO requests and its delays included, and protects the
 * state each regulator keeps (regulator.c). A regulator that switches the
 * line of a GPIO controller takes that controller's operation lock for the
 * request, after this one. Next links the lists of all buses, so the GPIO
 * line request can tell the lines that a regulator drives
 * (DmRegulatorDrivesLine). The dependency lock protects it.
 */
struct DmRegulatorList {
    struct DmRegulatorList* Next;
    struct DmRegulator*     Head;
    struct usched_mtx       OperationLock;
};

/**
 * @brief Register a supply owner for every supported "regulator-fixed" and
 * "regulator-gpio" node in tree. An unsupported regulator is logged and gets
 * no owner. Takes the dependency lock itself once for each registration.
 * Sets up the list's operation lock, so call it once for a list.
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
 * @return OS_EOK, or OS_EBUSY while a device still holds or has reserved a
 *         regulator. Nothing is removed in that case.
 */
__EXTERN oserr_t
DmRegulatorsRemove(
    _InOut_ struct DmRegulatorList* list);

/**
 * @brief Tell whether a registered regulator owner drives a GPIO line: the
 * enable line of a "regulator-fixed" or "regulator-gpio", or the selector line
 * of a "regulator-gpio". Such a line belongs to the owner, and no driver may
 * set it. Expects the dependency lock to be held.
 *
 * @param controller Firmware node offset of the GPIO controller.
 * @param line       Line number local to the controller.
 * @return Nonzero when a regulator of any list drives the line.
 */
__EXTERN int
DmRegulatorDrivesLine(
    _In_ uint32_t controller,
    _In_ uint32_t line);

#endif //!__DEVICED_DEPENDENCY_OWNERS_REGULATOR_H__
