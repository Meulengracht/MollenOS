/**
 * Copyright 2026, Philip Meulengracht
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
 * Firmware decoding of GPIO line references, such as the entries of a "gpios"
 * property. Everything here reads the device tree only. No hardware is touched.
 */

#ifndef __FIRMWARE_GPIO_H__
#define __FIRMWARE_GPIO_H__

#include <firmware/tree/tree.h>

// Bit 0 of a GPIO reference's flags cell: the line is active low.
#define FDT_GPIO_ACTIVE_LOW   0x1U

/**
 * @brief One decoded GPIO line reference, such as one entry of "gpios".
 * Controller is the firmware node offset of the GPIO controller. Line is the
 * line number local to that controller. Flags is the raw flags cell, where
 * FDT_GPIO_ACTIVE_LOW marks an active-low line.
 */
struct FdtGpioLine {
    uint32_t Controller;
    uint32_t Line;
    uint32_t Flags;
};

/**
 * @brief Check that a node is a GPIO controller whose lines deviced can name.
 * The node must have "gpio-controller" and "#gpio-cells" equal to 2, which is
 * the layout (line, flags) that a line reference and the GPIO contract carry.
 *
 * @param node Node of the GPIO controller.
 * @param cells Receives the value of "#gpio-cells" once it was read.
 * @return OS_EOK, OS_EINVALPARAMS for a malformed node or one without
 *         "gpio-controller" or "#gpio-cells", or OS_ENOTSUPPORTED for a cell
 *         count other than 2.
 */
__EXTERN oserr_t
FdtGpioControllerCheck(
    _In_  const struct FdtResources* node,
    _Out_ uint32_t*                  cells);

/**
 * @brief Decode one entry of a GPIO line property.
 *
 * Accepted properties are "gpios", "gpio" (the older regulator binding) and
 * any name ending in "-gpios". Each entry is a controller handle followed by
 * "#gpio-cells" cells. Only controllers with "gpio-controller" and two cells
 * (line, flags) are supported.
 *
 * @param tree Parsed firmware tree. The caller must hold a reference.
 * @param node Node offset of the device that has the property.
 * @param property Property name.
 * @param index Zero-based entry index.
 * @param line Receives the decoded entry on success. Unchanged on failure.
 * @return OS_EOK, OS_ENOENT when the property or entry is absent,
 *         OS_EINVALPARAMS for a malformed property or controller, or
 *         OS_ENOTSUPPORTED for a controller with another cell count.
 */
__EXTERN oserr_t
FdtGpioReference(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _In_  const char*           property,
    _In_  uint32_t              index,
    _Out_ struct FdtGpioLine*   line);

#endif //!__FIRMWARE_GPIO_H__
