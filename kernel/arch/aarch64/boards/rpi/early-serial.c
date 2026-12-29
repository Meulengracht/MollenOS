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

#include <arch/console.h>
#include <arm64/board.h>
#include <arm64/platform.h>
#include <arm64/serial-console.h>
#include <debug.h>
#include "early-serial.h"

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
#include <log.h>
#endif

void
Arm64BoardEarlyInitialize(void)
{
#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
    Arm64DeviceTreeConsole_t console;
    oserr_t                  status;

    status = Arm64DeviceTreeFindConsole(NULL, ARM64_UART_REGION_MINIMUM, &console);
    if (status != OS_EOK) {
        WARNING("Arm64BoardEarlyInitialize: no RP1 UART0 console address: %u", status);
        return;
    }

    g_arm64Platform.Uart = console.Address;
    g_arm64Platform.UartLength = console.Length;
#endif
}

void
RpiInitializeConsole(
    _In_ const struct Arm64Platform* platform)
{
    oserr_t status;

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
    // RP1 UART0 is the only output the user can see in this build. Usually
    // InitializeMachine has set it up already, right after memory setup, and
    // this call does nothing. If that failed, try again here and print the
    // lines stored since boot right away, so they are out before anything
    // later can hang.
    status = ArchConsoleSerialInitialize();
    if (status == OS_EOK) {
        LogFlush();
    } else if (status != OS_ENOENT) {
        WARNING(
            "Cannot map the RP1 UART0 console at 0x%llx (VALI_RPI5_EARLY_SERIAL_ADDRESS): %u",
            (unsigned long long)platform->Uart,
            status
        );
    }
#else
    (void)platform;
    status = ArchConsoleSerialInitialize();
    if (status != OS_EOK && status != OS_ENOENT) {
        TRACE("RpiInitializeConsole: serial console unavailable: %u", status);
    }
#endif
}
