/**
 * Copyright, Philip Meulengracht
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
 */

#ifndef __VALI_AARCH64_RPI_EARLY_SERIAL_H__
#define __VALI_AARCH64_RPI_EARLY_SERIAL_H__

#include <arm64/platform.h>

/**
 * @brief Starts the Raspberry Pi polled serial console once platform UART fields
 * are published.
 *
 * On VALI_RPI5_EARLY_SERIAL builds, retries ArchConsoleSerialInitialize if early init
 * could not map it, flushes buffered log lines on success, and warns if the
 * build-time UART address could not be mapped.
 *
 * @param platform Published platform description containing Uart and UartLength.
 */
__EXTERN void
RpiInitializeConsole(
    _In_ const struct Arm64Platform* platform);

#endif //!__VALI_AARCH64_RPI_EARLY_SERIAL_H__
