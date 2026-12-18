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
 * ARM64 early console: Arm PL011 UART
 * Polled transmit only. Firmware has set up the pinmux, divisor and clock,
 * and we keep them. The BCM2712 debug PL011 and the BCM2711 PL011 share this
 * register interface.
 */

#include <arm64/mmio.h>
#include "uart.h"

static oserr_t
__Pl011Prepare(
    _In_ volatile uint32_t* registers)
{
    // Nothing to check. The PL011 accepts data whenever its FIFO has room.
    (void)registers;
    return OS_EOK;
}

static oserr_t
__Pl011PutCharacter(
    _In_ volatile uint32_t* registers,
    _In_ unsigned char      character)
{
    unsigned int attempts;

    // Do not write DR until FR.TXFF clears: a full FIFO cannot accept a byte.
    for (attempts = 0; attempts < ARM64_UART_POLL_LIMIT; attempts++) {
        if (!(registers[ARM64_UART_FLAGS / ARM64_MMIO_REGISTER_SIZE] & ARM64_UART_TX_FULL)) {
            break;
        }
        __asm__ volatile("yield");
    }

    if (attempts == ARM64_UART_POLL_LIMIT) {
        return OS_ETIMEOUT;
    }

    registers[ARM64_UART_DATA / ARM64_MMIO_REGISTER_SIZE] = character;
    __asm__ volatile("dsb sy" ::: "memory");
    return OS_EOK;
}

const struct Arm64UartOperations g_arm64UartPl011 = {
    .Prepare = __Pl011Prepare,
    .PutCharacter = __Pl011PutCharacter
};
