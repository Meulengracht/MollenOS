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

#include <arm64/memory.h>
#include <arm64/platform.h>
#include "uart.h"

// Where the early console is in its life. It starts unused, becomes ready
// once its UART is mapped and prepared, and stops for the rest of the boot
// when a write gives up. Then we don't wait the polling limit again for every
// byte left in the boot log.
enum __ConsoleState {
    ConsoleUnavailable = 0,
    ConsoleReady,
    ConsoleStalled
};

static BootTerminal_t                    g_terminal;
static volatile uint32_t*                g_uart;
static const struct Arm64UartOperations* g_uartOperations;
static enum __ConsoleState               g_consoleState;

static const struct Arm64UartOperations*
__SelectUart(
    _In_ enum Arm64UartKind kind)
{
    switch (kind) {
        case Arm64UartPl011:
            return &g_arm64UartPl011;
#if defined(VALI_ARM64_GENI_CONSOLE)
        // Only built in when the option is on, see spcr.c for why.
        case Arm64UartGeni:
            return &g_arm64UartGeni;
#endif
        default:
            return NULL;
    }
}

oserr_t
ArchConsoleSerialInitialize(void)
{
    const struct Arm64UartOperations* operations;
    oserr_t                           status;

    if (!g_arm64Platform.Uart) {
        return OS_ENOENT;
    }

    // The UART stays mapped once it is, so a later call does not map it again.
    if (!g_uart) {
        operations = __SelectUart(g_arm64Platform.UartKind);
        if (!operations) {
            return OS_ENOTSUPPORTED;
        }

        g_uart = (void*)Arm64MapDevice(
            g_arm64Platform.Uart,
            g_arm64Platform.UartLength
        );
        if (!g_uart) {
            return OS_EOOM;
        }
        g_uartOperations = operations;
    }

    // Preserve the firmware's pinmux, divisor and clock setup. Only check that
    // the UART is usable, which a later call tries again if it failed.
    if (g_consoleState == ConsoleUnavailable) {
        status = g_uartOperations->Prepare(g_uart);
        if (status != OS_EOK) {
            return status;
        }
        g_consoleState = ConsoleReady;
    }

    g_terminal.AvailableOutputs |= VIDEO_UART;
    return OS_EOK;
}

void
ArchConsoleSerialPutChar(
    _In_ int character)
{
    // The kernel log holds its lock while it writes to us. So a transmit
    // failure can't be logged from here, as that would enter the log again
    // with its lock already held.
    if (g_consoleState != ConsoleReady) {
        return;
    }

    // Serial terminals need a carriage return to start the next line at column zero.
    if (character == '\n') {
        ArchConsoleSerialPutChar('\r');
        if (g_consoleState != ConsoleReady) {
            return;
        }
    }

    if (g_uartOperations->PutCharacter(g_uart, (unsigned char)character) != OS_EOK) {
        g_consoleState = ConsoleStalled;
    }
}

BootTerminal_t*
ArchConsoleGetTerminal(void)
{
    return &g_terminal;
}
