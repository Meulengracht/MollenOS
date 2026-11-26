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
 * Collection of the platform devices of a firmware tree. See collect.c.
 */

#ifndef __DEVICED_PLATFORM_LIFECYCLE_COLLECT_H__
#define __DEVICED_PLATFORM_LIFECYCLE_COLLECT_H__

#include <bus/platform/records.h>

/**
 * @brief Collect devices for publication from validated firmware descriptions.
 * Needs no lock. The bus is still being created.
 *
 * @param bus Empty inventory. On failure, bus keeps any entries already added.
 * @param tree Shared parsed firmware inventory.
 * @return OS_EOK or a description or allocation error.
 */
__EXTERN oserr_t
PlatformCollectDevices(
    _InOut_ struct PlatformBus* bus,
    _In_    struct FdtTree*     tree);

#endif //!__DEVICED_PLATFORM_LIFECYCLE_COLLECT_H__
