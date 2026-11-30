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
 * What deviced checks for a PL011 UART inside RP1 before it is prepared, see
 * serial.h.
 */

#include <bus/rp1/serial.h>
#include <bus/rp1/bus.h>
#include <bus/rp1/registers.h>
#include <ddk/utils.h>
#include <fdt/reader.h>

// The UART node names two clocks: "uartclk" (clk_uart) first, then
// "apb_pclk" (the register clock, which runs whenever RP1 runs).
#define RP1_SERIAL_UART_CLOCK_INDEX 0U

int
Rp1SerialIsDevice(
    _In_ const struct Rp1Child* child)
{
    return FdtStringListContains(child->Firmware.Compatible, child->Firmware.CompatibleLength, "arm,pl011-axi");
}

oserr_t
Rp1SerialCheckPrepare(
    _In_ const struct Rp1Child* child)
{
    const struct FdtPlatformDependency* uartClock = NULL;
    const struct FdtResources*          node;
    uint32_t                            position = 0;
    uint32_t                            index;
    uint32_t                            count;
    oserr_t                             status;

    node = FdtTreeNode(child->Bus->Host->Tree, child->Firmware.NodeOffset);
    if (node == NULL) {
        ERROR("Rp1SerialCheckPrepare: device %u node %u is not in the device tree",
            child->DeviceId, child->Firmware.NodeOffset);
        return OS_ENOENT;
    }

    // The plan lists the node's clocks in the order of its "clocks" property,
    // mixed with its other dependencies.
    for (uint32_t i = 0; i < child->Consumer.PlanCount; i++) {
        if (child->Consumer.Plan[i].Kind != FdtPlatformClock) {
            continue;
        }
        if (position++ == RP1_SERIAL_UART_CLOCK_INDEX) {
            uartClock = &child->Consumer.Plan[i];
        }
    }

    if (uartClock == NULL) {
        WARNING("Rp1SerialCheckPrepare: node %u names no clocks", node->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    status = FdtNameIndex(node->ClockNames, node->ClockNamesLength, "uartclk", &index, &count);
    if (status != OS_EOK || index != RP1_SERIAL_UART_CLOCK_INDEX) {
        WARNING("Rp1SerialCheckPrepare: node %u has no \"uartclk\" as its first clock name (%u)",
            node->NodeOffset, status);
        return OS_ENOTSUPPORTED;
    }

    if (uartClock->ArgumentCount != 1 || uartClock->Arguments[0] != RP1_CLOCK_ID_UART) {
        WARNING("Rp1SerialCheckPrepare: node %u clock 0 has %u arguments (first %u), clock ID %u is supported",
            node->NodeOffset, uartClock->ArgumentCount,
            uartClock->ArgumentCount != 0 ? uartClock->Arguments[0] : 0, RP1_CLOCK_ID_UART);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}
