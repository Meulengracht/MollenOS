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
 * Absolute ACPI namespace paths in one spelling. See firmware/acpi/path.h.
 * The file is plain string code without kernel calls, so the host tests in
 * testing/ build it as it is.
 */

#include <firmware/acpi/path.h>

// Every ACPI name segment is four characters long. Shorter names are padded
// with '_' at the end.
#define __ACPI_NAME_LENGTH 4

static int
__IsLeadCharacter(
    _In_ char character)
{
    return (character >= 'A' && character <= 'Z') || character == '_';
}

static int
__IsNameCharacter(
    _In_ char character)
{
    return __IsLeadCharacter(character) || (character >= '0' && character <= '9');
}

oserr_t
AcpiPathNormalize(
    _In_  const char* path,
    _In_  size_t      pathCapacity,
    _Out_ char*       output,
    _In_  size_t      outputLength)
{
    size_t in = 1;
    size_t out = 1;
    size_t segment;

    if (path == NULL || output == NULL || pathCapacity == 0 || outputLength == 0) {
        return OS_EINVALPARAMS;
    }

    // Only absolute paths are accepted. A device path always has at least one
    // segment after the root, so "\" alone is refused too.
    if (path[0] != '\\') {
        return OS_EINVALPARAMS;
    }

    // First pass: check the path and count the padded length. Nothing is
    // written until the whole path is known to be valid and to fit.
    for (;;) {
        segment = 0;
        while (in < pathCapacity && path[in] != '.' && path[in] != '\0') {
            if (segment == __ACPI_NAME_LENGTH ||
                !(segment == 0 ? __IsLeadCharacter(path[in]) : __IsNameCharacter(path[in]))) {
                return OS_EINVALPARAMS;
            }
            segment++;
            in++;
        }
        if (segment == 0 || in == pathCapacity) {
            return OS_EINVALPARAMS;
        }

        out += __ACPI_NAME_LENGTH;
        if (path[in] == '\0') {
            break;
        }

        // A '.' separates two segments.
        out++;
        in++;
    }

    // The padded path and its NUL must fit.
    if (out >= outputLength) {
        return OS_EBUFFER;
    }

    // Second pass: copy each segment and pad it to four characters.
    output[0] = '\\';
    in = 1;
    out = 1;
    for (;;) {
        segment = 0;
        while (path[in] != '.' && path[in] != '\0') {
            output[out++] = path[in++];
            segment++;
        }
        while (segment < __ACPI_NAME_LENGTH) {
            output[out++] = '_';
            segment++;
        }
        if (path[in] == '\0') {
            break;
        }
        output[out++] = '.';
        in++;
    }
    output[out] = '\0';
    return OS_EOK;
}
