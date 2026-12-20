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
 * What deviced checks for a PL011 UART inside RP1 before it is prepared. The
 * rp1 driver starts the UART clock (clk_uart) through the clock owner of the
 * clock block, and sets the pin function of its lines through the pin owner
 * of the GPIO block, when the dependency layer prepares the device. For the
 * files in bus/rp1 only.
 */

#ifndef __RP1_SERIAL_H__
#define __RP1_SERIAL_H__

#include <os/osdefs.h>

// Forward declarations
struct Rp1Child;

/**
 * @brief Check whether the firmware compatible list names an RP1 PL011 UART
 * ("arm,pl011-axi").
 *
 * @param child RP1 inventory entry with a validated compatible list.
 * @return Nonzero for an RP1 UART.
 */
int
Rp1SerialIsDevice(
    _In_ const struct Rp1Child* child);

/**
 * @brief Check the firmware description of a UART before it is prepared.
 * Its first clock must be named "uartclk" and be clk_uart, because the PL011
 * driver reads the rate of clock 0 to set its baud rate. Changes nothing.
 *
 * @param child UART child whose dependency plan decoded. The caller holds
 *              the bus lock.
 * @return OS_EOK, or OS_ENOTSUPPORTED for another clock layout.
 */
oserr_t
Rp1SerialCheckPrepare(
    _In_ const struct Rp1Child* child);

#endif //!__RP1_SERIAL_H__
