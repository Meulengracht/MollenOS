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
 * Picks the PL011 the kernel writes its log to. This file only reads the
 * tree, so the host tests in testing/devicetree can build it on its own.
 */

#include <devicetree.h>
#include <string.h>

#include "serial-console.h"

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
#include <debug.h>

// On BCM2712 boards the alias serial0 names RP1 UART0, the PL011 wired to
// GPIO 14 and 15 on the 40-pin header. RP1 is a separate chip behind the
// SoC's PCIe host, so the node sits below a PCI bus in the tree.
#define __EARLY_SERIAL_ALIAS "serial0"

/**
 * @brief Finds the node behind the alias serial0.
 *
 * The node's status is not checked. The tree lists RP1 UART0 as "disabled",
 * and only the firmware's own switch (enable_rp1_uart=1 in config.txt) makes
 * the port usable. The firmware does that by setting up the port, not by
 * changing the tree we read, so the status can't tell us anything here.
 *
 * Each reason for not finding the port is logged as a warning. Without a
 * console the log is only kept in memory, so these lines can be read later
 * through the syslog service, but never on a serial port.
 *
 * @param tree Parsed device tree.
 * @param pathOut Receives the alias value, the full path of the node.
 * @return The node, or NULL when the alias is missing or does not name a PL011.
 */
static const DeviceTreeNode_t*
__FindEarlySerial(
    _In_  const DeviceTree_t* tree,
    _Out_ const char**        pathOut)
{
    const DeviceTreeNode_t* aliases;
    const DeviceTreeNode_t* node;
    const char*             path;

    aliases = DeviceTreeFindPath(tree, "/aliases");
    if (!aliases) {
        WARNING("The tree has no /aliases node, the RP1 UART0 console is off");
        return NULL;
    }

    path = DeviceTreeReadString(aliases, __EARLY_SERIAL_ALIAS);
    if (!path) {
        WARNING("The tree has no alias " __EARLY_SERIAL_ALIAS ", the RP1 UART0 console is off");
        return NULL;
    }

    node = DeviceTreeFindPath(tree, path);
    if (!node) {
        WARNING(
            "Alias " __EARLY_SERIAL_ALIAS " names %s, which is not in the tree, the RP1 UART0 console is off",
            path
        );
        return NULL;
    }

    // RP1 UART0 only lists "arm,pl011-axi". The SoC PL011s list both names.
    // Both have the register layout that output.c writes to.
    if (!DeviceTreeIsCompatible(node, "arm,pl011-axi") &&
        !DeviceTreeIsCompatible(node, "arm,pl011")) {
        WARNING(
            "Alias " __EARLY_SERIAL_ALIAS " names %s, which is not a PL011, the RP1 UART0 console is off",
            path
        );
        return NULL;
    }

    *pathOut = path;
    return node;
}

/**
 * @brief Handles a picked console whose registers can't be used.
 *
 * The console is a debug aid. The tree the firmware passes on the board can
 * differ from the bundled file, for example in the ranges of the rp1 or PCIe
 * node. That must not stop a boot that would work without the console. So the
 * failure is logged, the console stays off, and the caller goes on.
 *
 * @param path Path of the picked node, from the alias serial0.
 * @param step The step that failed, used in the log line.
 * @param status The error of that step.
 * @param consoleOut Set to no console (all fields zero).
 * @return Always OS_EOK.
 */
static oserr_t
__ConsoleUnusable(
    _In_  const char*               path,
    _In_  const char*               step,
    _In_  oserr_t                   status,
    _Out_ Arm64DeviceTreeConsole_t* consoleOut)
{
    WARNING(
        "Alias " __EARLY_SERIAL_ALIAS " (%s): %s failed with %u, the RP1 UART0 console is off",
        path,
        step,
        status
    );
    memset(consoleOut, 0, sizeof(*consoleOut));
    return OS_EOK;
}

#else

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

/**
 * @brief Handles a picked console whose registers can't be used.
 *
 * The node named by stdout-path is the console the firmware asked for, so a
 * reg entry that can't be read or translated, or that is too short, is an
 * error in the tree. The error is returned and stops platform setup.
 *
 * @param path Unused in this build.
 * @param step Unused in this build.
 * @param status The error of the failed step.
 * @param consoleOut Left unchanged.
 * @return status.
 */
static oserr_t
__ConsoleUnusable(
    _In_  const char*               path,
    _In_  const char*               step,
    _In_  oserr_t                   status,
    _Out_ Arm64DeviceTreeConsole_t* consoleOut)
{
    (void)path;
    (void)step;
    (void)consoleOut;
    return status;
}

#endif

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

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
    node = __FindEarlySerial(tree, &path);
#else
    node = __FindChosenConsole(tree, &path);
#endif
    if (!node) {
        memset(consoleOut, 0, sizeof(*consoleOut));
        return OS_EOK;
    }

    // For RP1 UART0 the translation goes through the rp1 bus, the PCI bus of
    // the PCIe host and the axi bus, see __TranslateAddress in
    // kernel/devicetree/resources.c. What a failure here means depends on the
    // build, see __ConsoleUnusable.
    status = DeviceTreeReadRegister(node, 0, &address, &length);
    if (status != OS_EOK) {
        return __ConsoleUnusable(path, "reading the register address", status, consoleOut);
    }

    if (length < minimumLength) {
        return __ConsoleUnusable(path, "checking the register range length", OS_EINVALPARAMS, consoleOut);
    }

    consoleOut->Node = node;
    consoleOut->Path = path;
    consoleOut->Address = address;
    consoleOut->Length = length;
#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
    // The log keeps every line in memory until the serial port is set up, and
    // then prints all of them, so this line also reaches the port.
    DEBUG(
        "RP1 UART0 console %s at 0x%llx",
        path,
        (unsigned long long)address
    );
#endif
    return OS_EOK;
}
