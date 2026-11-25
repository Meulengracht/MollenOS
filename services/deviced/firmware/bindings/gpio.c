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
 * Firmware decoding of GPIO line references. See firmware/bindings/gpio.h.
 */

#include <firmware/bindings/gpio.h>
#include <ddk/utils.h>
#include <firmware/tree/decode-log.h>
#include <string.h>

oserr_t
FdtGpioControllerCheck(
    _In_  const struct FdtResources* node,
    _Out_ uint32_t*                  cells)
{
    uint32_t length;
    oserr_t  status;

    if (node->Malformed || node->ParentMalformed) {
        FDT_DECODE_ERROR("FdtGpioControllerCheck: node %u is malformed", node->NodeOffset);
        return OS_EINVALPARAMS;
    }

    if (FdtProperty(&node->View, "gpio-controller", &length) == NULL) {
        FDT_DECODE_ERROR("FdtGpioControllerCheck: node %u has no gpio-controller property", node->NodeOffset);
        return OS_EINVALPARAMS;
    }

    // Every GPIO controller must say how many cells follow its handle. Line
    // references cannot be read without that count.
    status = FdtScalar(&node->View, "#gpio-cells", cells);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("FdtGpioControllerCheck: node %u has a missing or malformed #gpio-cells (%u)",
                         node->NodeOffset, status);
        return OS_EINVALPARAMS;
    }

    // Two cells (line, flags) is the only layout the GPIO contract can carry.
    if (*cells != 2) {
        FDT_DECODE_ERROR("FdtGpioControllerCheck: node %u uses %u GPIO cells, only 2 are supported",
                         node->NodeOffset, *cells);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static int
__IsGpioProperty(
    _In_ const char* property)
{
    size_t length = strlen(property);

    if (!strcmp(property, "gpios") || !strcmp(property, "gpio")) {
        return 1;
    }
    return length > 6 && !strcmp(property + length - 6, "-gpios");
}

oserr_t
FdtGpioReference(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _In_  const char*           property,
    _In_  uint32_t              index,
    _Out_ struct FdtGpioLine*   line)
{
    const struct FdtResources* device = FdtTreeNode(tree, node);
    struct FdtResources        controller;
    const uint8_t*             bytes;
    const uint8_t*             arguments;
    uint32_t                   length;
    uint32_t                   offset = 0;
    uint32_t                   cells;
    uint32_t                   entry = 0;
    oserr_t                    status;

    if (device == NULL || property == NULL || !__IsGpioProperty(property)) {
        FDT_DECODE_ERROR("FdtGpioReference: node %u property %s is not a GPIO line property",
                         node, property == NULL ? "(null)" : property);
        return OS_EINVALPARAMS;
    }

    bytes = FdtProperty(&device->View, property, &length);
    if (bytes == NULL) {
        return OS_ENOENT;
    }

    // Entries can differ in size, since each controller sets its own cell
    // count. Walk from the start until the requested entry is reached.
    while (offset < length) {
        status = FdtNextReference(
            tree,
            bytes,
            length,
            "#gpio-cells",
            0,
            &offset,
            &controller,
            &arguments
        );
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("FdtGpioReference: node %u property %s has an invalid entry at byte %u (%u)",
                             node, property, offset, status);
            return status;
        }

        if (entry++ != index) {
            continue;
        }

        status = FdtGpioControllerCheck(&controller, &cells);
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("FdtGpioReference: node %u property %s entry %u names an unusable controller (%u)",
                             node, property, index, status);
            return status;
        }

        line->Controller = controller.NodeOffset;
        line->Line = FdtReadBe32(arguments);
        line->Flags = FdtReadBe32(arguments + 4);
        return OS_EOK;
    }
    return OS_ENOENT;
}
