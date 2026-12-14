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
 * Absolute ACPI namespace paths in one spelling
 * (docs/acpi-device-bus-design.md, D28).
 *
 * A name segment in the ACPI namespace is always four characters. Names
 * shorter than that are padded with '_' at the end, so "_SB" and "_SB_" are
 * the same name. Firmware tables such as the IORT often leave the padding
 * out ("\_SB.USB3"), while ACPICA always prints it ("\_SB_.USB3"). Two paths
 * can only be compared as text once both are written with padded segments.
 */

#ifndef __VALI_FIRMWARE_ACPI_PATH_H__
#define __VALI_FIRMWARE_ACPI_PATH_H__

#include <os/osdefs.h>

// Room for one padded path, the NUL included, wherever the kernel compares
// paths. It is the size of the Path field of OSFirmwareDmaQuery_t. A longer
// path can't be compared and is treated as a path that matches nothing.
#define ACPI_PATH_NORMALIZED_MAX 128

/**
 * @brief Writes an absolute ACPI path with every name segment padded to
 * four characters.
 *
 * The path must start with '\' and hold one or more name segments that are
 * separated by '.'. A segment has 1 to 4 characters. The first is 'A' to 'Z'
 * or '_', the others are 'A' to 'Z', '0' to '9' or '_'. Lowercase letters,
 * parent prefixes ('^') and an empty segment are refused, as firmware never
 * writes them in an absolute path. Examples: "\_SB.USB3" becomes
 * "\_SB_.USB3", and "\_SB_.PCI0.RP1" becomes "\_SB_.PCI0.RP1_".
 *
 * @param path          The path to read. Must be NUL terminated.
 * @param pathCapacity  Bytes that may be read from path, the NUL included.
 *                      A path with no NUL in that many bytes is refused.
 * @param output        Receives the padded path and its NUL. May not be the
 *                      same buffer as path.
 * @param outputLength  Size of output in bytes.
 * @return OS_EOK. OS_EINVALPARAMS when an argument is NULL or the path is not
 *         a valid absolute path. OS_EBUFFER when the padded path and its NUL
 *         do not fit output. output is only written on OS_EOK.
 */
KERNELABI oserr_t KERNELAPI
AcpiPathNormalize(
    _In_  const char* path,
    _In_  size_t      pathCapacity,
    _Out_ char*       output,
    _In_  size_t      outputLength);

#endif //!__VALI_FIRMWARE_ACPI_PATH_H__
