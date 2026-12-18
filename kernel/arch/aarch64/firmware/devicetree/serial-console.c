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
 * Picks the PL011 the kernel writes its log to. A normal build reads it from
 * the tree, except on BCM2712 boards, where the kernel has no serial console.
 * A VALI_RPI5_EARLY_SERIAL build uses the address it was built with.
 * This file only reads the tree, so the host tests in testing/devicetree can
 * build it on its own.
 */

#include <firmware/dt/devicetree.h>
#include <string.h>

#include <arm64/serial-console.h>

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
#include <debug.h>

// cmake/HandleFeatureFlags.cmake passes both defines together.
#if !defined(__OSCONFIG_RPI5_EARLY_SERIAL_ADDRESS)
#error "__OSCONFIG_RPI5_EARLY_SERIAL needs __OSCONFIG_RPI5_EARLY_SERIAL_ADDRESS (VALI_RPI5_EARLY_SERIAL_ADDRESS)"
#endif

// Size of the RP1 UART0 register block, from its reg entry in the BCM2712
// trees. output.c only uses DR (0x00) and FR (0x18) in it. Arm64MapDevice maps
// the one 4 KiB page that holds the block.
#define __EARLY_SERIAL_LENGTH 0x100ULL

oserr_t
Arm64DeviceTreeFindConsole(
    _In_  const DeviceTree_t*       tree,
    _In_  uint64_t                  minimumLength,
    _Out_ Arm64DeviceTreeConsole_t* consoleOut)
{
    // The tree can't give this address. Its ranges describe where Linux puts
    // RP1 after it resets PCIe and assigns the BARs itself (0x1f00030000 for
    // UART0). With enable_rp1_uart=1 the kernel starts with RP1 where the
    // firmware placed it, and the firmware prints that address as RP1_UART at
    // boot. So the address comes from the build, and the tree is not read.
    (void)tree;

    memset(consoleOut, 0, sizeof(*consoleOut));

    // The length is a constant, so this only fails if the caller needs more
    // registers than the port has. The console is a debug aid and must never
    // stop the boot, so it stays off and the reason is logged.
    if (__EARLY_SERIAL_LENGTH < minimumLength) {
        WARNING(
            "RP1 UART0 console is off, it needs 0x%llx bytes of registers and the port has 0x%llx",
            (unsigned long long)minimumLength,
            (unsigned long long)__EARLY_SERIAL_LENGTH
        );
        return OS_EOK;
    }

    consoleOut->Address = __OSCONFIG_RPI5_EARLY_SERIAL_ADDRESS;
    consoleOut->Length = __EARLY_SERIAL_LENGTH;

    // The log keeps every line in memory until the serial port is set up, and
    // then prints all of them, so this line also reaches the port.
    DEBUG(
        "RP1 UART0 console at 0x%llx (VALI_RPI5_EARLY_SERIAL_ADDRESS)",
        (unsigned long long)consoleOut->Address
    );
    return OS_EOK;
}

#else

#include <debug.h>

// Root compatible of Raspberry Pi 5, 500 and Compute Module 5 boards.
#define __BCM2712_COMPATIBLE "brcm,bcm2712"

/**
 * @brief Tells whether the kernel leaves the serial console of this board to
 * a userspace driver.
 *
 * On BCM2712 boards the stdout-path console is the SoC debug UART (serial10).
 * It is on a 3-pin connector of the Raspberry Pi 5 and on test pads of the
 * Compute Module 5, so most setups have nothing connected to it. The serial
 * port on GPIO 14 and 15 is RP1 UART0 (serial0), which sits behind PCIe and
 * only works after deviced has started RP1. The syslog service sends the log
 * there through the PL011 driver. The kernel stays off the debug UART, so it
 * does not spend time with interrupts disabled printing to a port nobody
 * reads.
 *
 * @param tree Parsed device tree.
 * @return Nonzero when the kernel must not use a serial console.
 */
static int
__ConsoleIsLeftToDriver(
    _In_ const DeviceTree_t* tree)
{
    const DeviceTreeNode_t* root;

    root = DeviceTreeFindPath(tree, "/");
    if (!root) {
        return 0;
    }
    return DeviceTreeIsCompatible(root, __BCM2712_COMPATIBLE);
}

/**
 * @brief Finds the enabled PL011 named by /chosen stdout-path.
 *
 * @param tree Parsed device tree.
 * @param pathOut Receives the stdout-path value.
 * @return The node, or NULL when there is no stdout-path, or when it names a
 *         node that is disabled or is not a PL011.
 */
static const DeviceTreeNode_t*
__FindChosenConsole(
    _In_  const DeviceTree_t* tree,
    _Out_ const char**        pathOut)
{
    const DeviceTreeNode_t* chosen;
    const DeviceTreeNode_t* node;
    const char*             path;

    chosen = DeviceTreeFindPath(tree, "/chosen");
    if (!chosen) {
        return NULL;
    }

    // The value may name an alias and carry port options, such as
    // "serial10:115200n8". DeviceTreeFindPath resolves the alias and ignores
    // the options.
    path = DeviceTreeReadString(chosen, "stdout-path");
    if (!path) {
        return NULL;
    }

    node = DeviceTreeFindPath(tree, path);
    if (!node || !DeviceTreeIsEnabled(node) || !DeviceTreeIsCompatible(node, "arm,pl011")) {
        return NULL;
    }

    *pathOut = path;
    return node;
}

oserr_t
Arm64DeviceTreeFindConsole(
    _In_  const DeviceTree_t*       tree,
    _In_  uint64_t                  minimumLength,
    _Out_ Arm64DeviceTreeConsole_t* consoleOut)
{
    const DeviceTreeNode_t* node;
    const char*             path = NULL;
    uint64_t                address;
    uint64_t                length;
    oserr_t                 status;

    // The log is still kept in memory, so the lines logged before the driver
    // starts reach the serial port once the syslog service can write to it.
    if (__ConsoleIsLeftToDriver(tree)) {
        memset(consoleOut, 0, sizeof(*consoleOut));
        DEBUG("BCM2712: kernel serial console is off, syslogd prints the log through the PL011 driver "
              "(build with VALI_RPI5_EARLY_SERIAL for kernel output on GPIO 14)");
        return OS_EOK;
    }

    node = __FindChosenConsole(tree, &path);
    if (!node) {
        memset(consoleOut, 0, sizeof(*consoleOut));
        return OS_EOK;
    }

    // OS_ENOTSUPPORTED means the port sits behind a bus layout the kernel
    // can't translate, such as a PCI bus with three address cells. The tree is
    // valid, the kernel just can't reach the port, so there is no console.
    // Any other error, or a range that is too short, is an error in the tree,
    // because the firmware asked for this console.
    status = DeviceTreeReadRegister(node, 0, &address, &length);
    if (status == OS_ENOTSUPPORTED) {
        memset(consoleOut, 0, sizeof(*consoleOut));
        WARNING("%s: kernel serial console is off, the port is behind a bus the kernel can't translate (such as PCI)",
                path);
        return OS_EOK;
    } else if (status != OS_EOK) {
        return status;
    }

    if (length < minimumLength) {
        return OS_EINVALPARAMS;
    }

    consoleOut->Node = node;
    consoleOut->Path = path;
    consoleOut->Address = address;
    consoleOut->Length = length;
    return OS_EOK;
}

#endif
