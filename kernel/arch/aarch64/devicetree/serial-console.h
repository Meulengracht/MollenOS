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
 * Picks the PL011 the kernel writes its log to, and its CPU address. Mapping
 * and using the port is done elsewhere.
 */

#ifndef __ARM64_DT_SERIAL_CONSOLE_H__
#define __ARM64_DT_SERIAL_CONSOLE_H__

#include <firmware/dt/devicetree.h>

/**
 * @brief The serial port picked as the kernel console.
 *
 * Address and Length are zero when there is no console. Address is the CPU
 * physical address of the first register. Length is the size of the
 * register range in bytes.
 *
 * Node and Path are only set for a console read from the tree. They are
 * borrowed from the tree and only valid while the tree is alive. Path is the
 * stdout-path value the node was looked up by, which may be an alias with
 * options (for example "serial10:115200n8"). A VALI_RPI5_EARLY_SERIAL build
 * does not read the tree, so both are NULL there.
 */
typedef struct Arm64DeviceTreeConsole {
    const DeviceTreeNode_t* Node;
    const char*             Path;
    uint64_t                Address;
    uint64_t                Length;
} Arm64DeviceTreeConsole_t;

/**
 * @brief Picks the kernel serial console and its CPU address.
 *
 * A normal build uses the node named by /chosen stdout-path. That node must
 * be enabled and compatible with "arm,pl011". The register range is its
 * first reg entry, translated with DeviceTreeReadRegister, and it must be at
 * least minimumLength bytes long. If the range can't be read or translated,
 * or is too short, the error is returned. The firmware asked for this
 * console, so the tree is broken.
 *
 * The one exception is a port behind a bus that DeviceTreeReadRegister
 * refuses with OS_ENOTSUPPORTED, such as a PCI bus with three address cells.
 * That tree is valid, the kernel just can't reach the port. There is no
 * console then, and a warning that names the stdout-path is logged.
 *
 * A normal build on a BCM2712 board (root compatible "brcm,bcm2712") has no
 * console. The syslog service prints the log on RP1 UART0 through the PL011
 * driver instead. See serial-console.c for why.
 *
 * A build with __OSCONFIG_RPI5_EARLY_SERIAL does not read the tree. The
 * console is RP1 UART0 at __OSCONFIG_RPI5_EARLY_SERIAL_ADDRESS (the build
 * setting VALI_RPI5_EARLY_SERIAL_ADDRESS) with a 0x100 byte range. See
 * serial-console.c for why the tree can't give this address. This build
 * always returns OS_EOK. The console is a debug aid and must not stop the
 * boot.
 *
 * @param tree Parsed device tree. Not read in a VALI_RPI5_EARLY_SERIAL build.
 * @param minimumLength Smallest register range the caller can use, in bytes.
 * @param consoleOut Receives the console on success. All fields are zero when
 *        there is no usable console. Unchanged on failure.
 * @return OS_EOK with or without a console. In a normal build, any error from
 *         DeviceTreeReadRegister other than OS_ENOTSUPPORTED, or
 *         OS_EINVALPARAMS when the range is shorter than minimumLength.
 */
KERNELAPI oserr_t KERNELABI
Arm64DeviceTreeFindConsole(
    _In_  const DeviceTree_t*       tree,
    _In_  uint64_t                  minimumLength,
    _Out_ Arm64DeviceTreeConsole_t* consoleOut);

#endif //!__ARM64_DT_SERIAL_CONSOLE_H__
