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
 * ARM64 early console UARTs
 * Each UART kind the kernel console can print to has a small set of polled
 * transmit operations. output.c picks one set when the console is set up.
 */

#ifndef __VALI_ARM64_UART_H__
#define __VALI_ARM64_UART_H__

#include <arm64/platform.h>
#include <os/osdefs.h>

// PL011 DR transmits bytes. FR.TXFF[5] means its transmit FIFO is full.
#define ARM64_UART_DATA   0x00U
#define ARM64_UART_FLAGS  0x18U
#define ARM64_UART_TX_FULL (1U << 5)

// There is no timer or scheduler yet when the early console is set up, so
// every wait on a UART register is limited by a number of attempts instead of
// by time. The limit only makes sure boot can't hang on a UART that never
// becomes ready. It does not match any specific amount of time.
#define ARM64_UART_POLL_LIMIT 1000000U

/**
 * @brief Polled transmit operations of one UART kind.
 *
 * Both operations get the mapped register block. No interrupts are used, and
 * the UART keeps the clock, baud rate and line settings firmware left on it.
 *
 * Prepare is called once after the registers are mapped. It checks that the
 * UART is in a state the console can use, and waits for a transfer firmware
 * may have left running. It returns OS_EOK, or an error if the console must
 * not use this UART.
 *
 * PutCharacter sends one character and waits until the UART took it. It
 * returns OS_EOK, or OS_ETIMEOUT if the UART did not get ready within
 * ARM64_UART_POLL_LIMIT attempts. The console then stops using the UART.
 */
struct Arm64UartOperations {
    oserr_t (*Prepare)(volatile uint32_t* registers);
    oserr_t (*PutCharacter)(volatile uint32_t* registers, unsigned char character);
};

extern const struct Arm64UartOperations g_arm64UartPl011;
extern const struct Arm64UartOperations g_arm64UartGeni;

#endif //!__VALI_ARM64_UART_H__
