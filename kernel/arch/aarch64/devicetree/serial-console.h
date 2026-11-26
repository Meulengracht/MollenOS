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
 * ARM Device Tree Serial Console
 * Picks the PL011 the kernel writes its log to, and reads its CPU address
 * from the device tree. Mapping and using the port is done elsewhere.
 */

#ifndef __ARM64_DT_SERIAL_CONSOLE_H__
#define __ARM64_DT_SERIAL_CONSOLE_H__

#include <devicetree.h>

/**
 * @brief The serial port picked as the kernel console.
 *
 * Node is NULL when no console was picked. Node and Path are borrowed from the tree and are only valid while the tree
 * is alive. Path is the text the node was looked up by. For the /chosen
 * stdout-path console that is the stdout-path value, which may be an alias
 * with options (for example "serial10:115200n8"). For the RP1 UART0 console
 * it is the full node path from the serial0 alias. Address is the CPU
 * physical address of the first register, after translation through every
 * bus above the node. Length is the size of the register range in bytes.
 */
typedef struct Arm64DeviceTreeConsole {
    const DeviceTreeNode_t* Node;
    const char*             Path;
    uint64_t                Address;
    uint64_t                Length;
} Arm64DeviceTreeConsole_t;

/**
 * @brief Picks the kernel serial console and reads its CPU address.
 *
 * A normal build uses the node named by /chosen stdout-path. That node must
 * be enabled and compatible with "arm,pl011".
 *
 * A build with __OSCONFIG_RPI5_EARLY_SERIAL uses the node named by the alias
 * serial0 instead, which is RP1 UART0 on BCM2712 boards. That node must be
 * compatible with "arm,pl011-axi" or "arm,pl011". Its status is not checked.
 * See serial-console.c for why.
 *
 * The register range is the first reg entry of the node, translated with
 * DeviceTreeReadRegister. It must be at least minimumLength bytes long.
 *
 * When the picked node's range can't be read, can't be translated or is too
 * short, the two builds differ:
 * - A normal build returns the error. The firmware asked for this console,
 *   so the tree is broken.
 * - A build with __OSCONFIG_RPI5_EARLY_SERIAL logs a warning that names the
 *   alias path, the failed step and the error, and returns OS_EOK with no
 *   console. The console is a debug aid and must not stop the boot.
 *
 * @param tree Parsed device tree.
 * @param minimumLength Smallest register range the caller can use, in bytes.
 * @param consoleOut Receives the console on success. Node is NULL (and the
 *        other fields are zero) when there is no usable console.
 *        Unchanged on failure.
 * @return OS_EOK when the tree was read, with or without a console.
 *         In a normal build, any error from DeviceTreeReadRegister, or
 *         OS_EINVALPARAMS when the range is shorter than minimumLength.
 */
KERNELAPI oserr_t KERNELABI
Arm64DeviceTreeFindConsole(
    _In_  const DeviceTree_t*       tree,
    _In_  uint64_t                  minimumLength,
    _Out_ Arm64DeviceTreeConsole_t* consoleOut);

#endif //!__ARM64_DT_SERIAL_CONSOLE_H__
