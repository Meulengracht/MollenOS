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
 * RP1 UART setup. A PL011 port inside RP1 needs two things from outside the
 * port before its driver can use it: the UART reference clock (clk_uart) and
 * the pin function of its GPIO lines. Both are RP1 registers that other
 * children share, so deviced sets them up on DevicePrepare and restores them
 * on DeviceStop. For the files in bus/rp1 only.
 */

#ifndef __RP1_SERIAL_H__
#define __RP1_SERIAL_H__

#include <os/types/device.h>

// Forward declarations
struct Rp1Child;
struct Rp1Serial;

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
 * @brief Check preparation before adding an interrupt reference for a UART.
 *
 * @param child Inventory entry. The caller must hold the bus lock.
 * @param principal Verified process, or zero for a trusted internal query.
 * @return OS_EOK for a prepared UART or a child that is not a UART.
 *         OS_EBUSY while the bus shuts down or before DevicePrepare.
 *         OS_EPERMISSIONS when another process prepared the UART.
 */
oserr_t
Rp1SerialStatus(
    _In_ const struct Rp1Child* child,
    _In_ uuid_t                 principal);

/**
 * @brief Handle the stage and clock rate requests of a UART driver.
 * The caller must hold the RP1 bus lock.
 *
 * DevicePrepare checks the firmware description, maps the clock and GPIO
 * blocks, starts clk_uart from the crystal and sets the pin group named by
 * the node's default pin state. DeviceStop restores every changed register.
 * OSIOCTLREQUEST_CLOCK_RATE answers for clock 0 ("uartclk") of a prepared
 * UART. All RP1 UARTs share clk_uart, so only one UART of a bus can be
 * prepared at a time. DevicePrepare of another one gives OS_EBUSY.
 *
 * @param child Registered UART child on a ready RP1 C0 bus.
 * @param principal Driver process verified by the transport.
 * @param request OSIOCTLREQUEST_DEVICE_SET_STAGE or OSIOCTLREQUEST_CLOCK_RATE.
 * @param buffer Exact request structure. A clock rate answer is written back into it.
 * @param length Size of buffer.
 * @return OS_EOK or a validation or hardware error. Retry a failed DeviceStop.
 */
oserr_t
Rp1SerialControl(
    _InOut_ struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length);

/**
 * @brief Restore the clock and pin registers and release the mappings.
 * The driver must have stopped the port and released its interrupt source.
 *
 * @param child UART child, with the bus lock held.
 * @return OS_EOK when nothing is left to undo. OS_EBUSY while the driver
 *         still holds an interrupt source, or a cleanup error. Keep the child
 *         and retry on error.
 */
oserr_t
Rp1SerialRelease(
    _InOut_ struct Rp1Child* child);

#endif //!__RP1_SERIAL_H__
