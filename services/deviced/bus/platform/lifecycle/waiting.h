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
 * Devices that wait for a dependency owner before they are given to a driver.
 * See waiting.c.
 */

#ifndef __DEVICED_PLATFORM_LIFECYCLE_WAITING_H__
#define __DEVICED_PLATFORM_LIFECYCLE_WAITING_H__

#include <bus/platform/records.h>

/**
 * @brief How PlatformWaitingCheckLocked logs the first missing dependency.
 * TRACE lines are compiled out unless waiting.c defines __TRACE.
 */
enum PlatformWaitingLog {
    PlatformWaitingLogNone,
    PlatformWaitingLogTrace,
    PlatformWaitingLogNotice
};

/**
 * @brief Decide whether a device must wait before it is given to a driver.
 * A device waits when its dependency plan decodes and has an entry that is
 * neither fixed nor handled by a registered owner. A device whose plan does
 * not decode does not wait. Its DevicePrepare reports the decoding error, as
 * before. The caller must hold Bus->Lock.
 *
 * The check reads the plan stored on the device (plan.c), so a plan that did
 * not decode logs nothing here.
 *
 * @param entry Published or about to be published device.
 * @param log PlatformWaitingLogNone, or the level of one line that names
 *            the first missing dependency.
 * @return Nonzero when the device must wait.
 */
__EXTERN int
PlatformWaitingCheckLocked(
    _In_ struct PlatformEntry*   entry,
    _In_ enum PlatformWaitingLog log);

/**
 * @brief Hand waiting devices to their drivers once nothing is missing.
 * Queues a job that enables driver binding, then sets Binding to
 * PlatformBindingAllowed. Binding cannot run here, because the caller holds
 * Bus->Lock and possibly the DMA lock, and binding takes both. A device whose
 * job could not be queued keeps waiting, and the next call tries again.
 * The caller must hold Bus->Lock.
 *
 * @param bus Bus whose waiting devices are checked.
 */
__EXTERN void
PlatformWaitingReleaseLocked(
    _In_ struct PlatformBus* bus);

/**
 * @brief Log the devices that wait for dependency owners and that a known
 * driver matches. Call it once the driver configurations are known. Logs one
 * NOTICE line per such device and one summary line. Takes Bus->Lock.
 *
 * @param bus Published bus.
 */
__EXTERN void
PlatformWaitingReport(
    _In_ struct PlatformBus* bus);

#endif //!__DEVICED_PLATFORM_LIFECYCLE_WAITING_H__
