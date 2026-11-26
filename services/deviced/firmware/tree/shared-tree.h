/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The device tree that firmware hands to deviced. It is mapped and parsed
 * once as a startup step, and every bus then reads the same tree.
 * shared-tree.c implements this header.
 */

#ifndef __FIRMWARE_SHARED_TREE_H__
#define __FIRMWARE_SHARED_TREE_H__

#include <firmware/tree/tree.h>
#include <startup.h>

/**
 * @brief Map and parse the service's device tree before starting bus discovery.
 * The service must serialize startup and shutdown. Add a tree reference
 * before storing descriptions that point into the firmware blob beyond discovery.
 * Terminal validation failures are remembered until FirmwareShutdown succeeds.
 * Cleanup failures always request another attempt before reporting terminal failure.
 *
 * @param result Caller-provided storage. Complete on success or absence, retry
 *               for pending work, or terminal failure.
 */
__EXTERN void
FirmwareInitialize(
    _Out_ struct DmStartupResult* result);

/**
 * @brief Read the last initialization outcome without mapping or parsing firmware.
 *
 * @param result Caller-provided storage. Retry before initialization or while
 *               failed-parse cleanup is unfinished.
 */
__EXTERN void
FirmwareGetStartupResult(
    _Out_ struct DmStartupResult* result);

/**
 * @brief Return the initialized shared tree.
 * Add a reference before using it beyond the current operation.
 *
 * @return Shared inventory, or NULL when no parsed device tree is available.
 */
__EXTERN struct FdtTree*
FirmwareGetTree(void);

/**
 * @brief Unmap and free firmware after all consumers have released it.
 * If consumers are busy or unmapping fails, the caller must retry cleanup.
 *
 * @return OS_EOK, OS_EBUSY, or the unmap error.
 */
__EXTERN oserr_t
FirmwareShutdown(void);

#endif //!__FIRMWARE_SHARED_TREE_H__
