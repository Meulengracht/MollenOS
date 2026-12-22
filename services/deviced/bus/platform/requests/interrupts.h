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
 * Fixed interrupt sources of platform devices. See interrupts.c.
 */

#ifndef __DEVICED_PLATFORM_REQUESTS_INTERRUPTS_H__
#define __DEVICED_PLATFORM_REQUESTS_INTERRUPTS_H__

#include <bus/platform/records.h>

/**
 * @brief Query fixed sources after checking their controllers with the kernel.
 * Call with the device busy and without Bus->Lock.
 *
 * @param entry Prepared device.
 * @param buffer DeviceInterruptSourceQuery selecting one firmware index. Updated on success.
 * @param length Must equal sizeof(DeviceInterruptSourceQuery).
 * @return OS_EOK, OS_EBUSY before preparation, or a validation or controller error.
 */
__EXTERN oserr_t
PlatformInterruptQuery(
    _In_    struct PlatformEntry* entry,
    _InOut_ void*                 buffer,
    _In_    size_t                length);

/**
 * @brief Reserve, enable, disable or release a fixed interrupt source.
 * Call with the device busy and without Bus->Lock. The leases of a device
 * are changed only here.
 *
 * @param entry Device containing the source list.
 * @param principal Verified process identity, never read from the request body.
 * @param buffer DeviceInterruptSourceRequest. Reserve selects one source by Index.
 * @param length Exact wire request size.
 * @return OS_EOK or a validation, access or kernel error. If attachment
 *         is uncertain or closing fails, the lease stays active and prevents
 *         device dependencies from being released.
 */
__EXTERN oserr_t
PlatformInterruptControl(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    void*                 buffer,
    _In_    size_t                length);

/**
 * @brief Release every lease of a device whose driver process has ended.
 * Each lease is released as its driver would release it, with the process
 * that holds it (DmInterruptLeaseControl), so the kernel attachment is
 * closed before the lease is cleared. The kernel has already removed the
 * interrupt groups of the ended process, and its answer that the group is
 * gone (OS_ENOENT) counts as released. A lease whose release fails stays,
 * is logged, and the next lease is released anyway.
 * Call with the device busy and without Bus->Lock.
 *
 * @param entry Device whose driver ended.
 */
__EXTERN void
PlatformInterruptsRelease(
    _InOut_ struct PlatformEntry* entry);

/**
 * @brief Tell whether an interrupt source of a device still has a lease.
 * Call with the device busy, or with Bus->Lock held and the device idle.
 *
 * @param entry Device to check.
 * @param index Receives the first source with a lease when the answer is
 *              nonzero. May be NULL.
 * @return Nonzero while a source has a lease, pending or attached.
 */
__EXTERN int
PlatformInterruptsInUse(
    _In_      const struct PlatformEntry* entry,
    _Out_Opt_ uint32_t*                   index);

#endif //!__DEVICED_PLATFORM_REQUESTS_INTERRUPTS_H__
