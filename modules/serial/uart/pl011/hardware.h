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
 * Register work on one PL011 port: line settings, start and stop, and moving
 * bytes between the hardware FIFOs and the port's byte queues. Nothing here
 * talks to deviced or to clients, so the host tests can run it against a
 * modelled register window. The caller holds the port lock for every call.
 */

#ifndef __PL011_HARDWARE_H__
#define __PL011_HARDWARE_H__

#include <ddk/io.h>
#include <os/osdefs.h>

#include "buffer.h"

// Line settings a new port starts with: 115200 baud, 8 data bits, no parity,
// 1 stop bit. This is what the Raspberry Pi firmware and most serial
// adapters use.
#define PL011_DEFAULT_BAUD_RATE 115200U
#define PL011_DEFAULT_DATA_BITS 8U
#define PL011_DEFAULT_STOP_BITS 1U

// Data bits a port can send per byte.
#define PL011_MIN_DATA_BITS 5U
#define PL011_MAX_DATA_BITS 8U

enum Pl011Parity {
    PL011_PARITY_NONE,
    PL011_PARITY_ODD,
    PL011_PARITY_EVEN
};

enum Pl011FlowControl {
    PL011_FLOW_CONTROL_NONE,
    PL011_FLOW_CONTROL_RTS_CTS
};

/**
 * @brief Line settings of a port. DataBits is 5 to 8 and StopBits 1 or 2.
 */
typedef struct Pl011Line {
    uint32_t              BaudRate;
    uint32_t              DataBits;
    enum Pl011Parity      Parity;
    uint32_t              StopBits;
    enum Pl011FlowControl FlowControl;
} Pl011Line_t;

/**
 * @brief Where the baud rate of a port comes from.
 */
enum Pl011RateSource {
    // The driver divides the reference clock of the device (Device Tree).
    // Every line setting the divisor can reach may be used.
    PL011_RATE_FROM_CLOCK = 0,
    // ACPI gives no clock for an ARMH0011 port, so the driver can't work out
    // a divisor. The port keeps the divisor and the line control firmware
    // left, and the line is fixed at 115200 baud, 8 data bits, no parity, 1
    // stop bit, as Linux's sbsa-uart driver does for ARMH0011 without a
    // Device Tree (sbsa_uart_probe and sbsa_uart_set_termios in
    // drivers/tty/serial/amba-pl011.c).
    PL011_RATE_FIXED
};

/**
 * @brief Counts since the port was set up. See serial_counters in
 * protocols/contracts/serial.gr for what each one means.
 */
typedef struct Pl011Counters {
    uint64_t Received;
    uint64_t Sent;
    uint64_t FramingErrors;
    uint64_t ParityErrors;
    uint64_t Breaks;
    uint64_t Overruns;
    uint64_t Dropped;
} Pl011Counters_t;

/**
 * @brief Register state of one port.
 * Registers is the mapped register window, at least
 * PL011_WINDOW_MINIMUM_LENGTH bytes. Rate says where the baud rate comes
 * from. ClockRate is the reference clock (UARTCLK) in Hz, 0 with
 * PL011_RATE_FIXED. Line holds the settings in use once
 * Pl011HardwareStart has succeeded. Mask holds the PL011_INT_* causes the
 * port wants enabled. The fast interrupt handler clears IMSC, and
 * Pl011HardwareUnmask writes Mask back.
 */
typedef struct Pl011Hardware {
    DeviceIo_t*          Registers;
    enum Pl011RateSource Rate;
    uint64_t             ClockRate;
    Pl011Line_t          Line;
    uint32_t             Mask;
    Pl011Counters_t      Counters;
} Pl011Hardware_t;

/**
 * @brief Fill in the default line settings.
 * @param line Receives 115200 baud, 8 data bits, no parity, 1 stop bit and
 *             no flow control.
 */
__EXTERN void
Pl011LineDefault(
    _Out_ Pl011Line_t* line);

/**
 * @brief Work out the baud rate divisor for a reference clock.
 * The divisor is UARTCLK / (16 * baud), rounded to the nearest 64th.
 * @param clockRate Reference clock in Hz.
 * @param baudRate Wanted baud rate. Must not be zero.
 * @param integer Receives the IBRD value.
 * @param fraction Receives the FBRD value.
 * @return OS_EOK, OS_EINVALPARAMS for a zero baud rate, or OS_ENOTSUPPORTED
 *         when the divisor falls outside 1 to 65535 (the baud rate is too
 *         high or too low for this clock). Outputs are unchanged on failure.
 */
__EXTERN oserr_t
Pl011Divisor(
    _In_  uint64_t  clockRate,
    _In_  uint32_t  baudRate,
    _Out_ uint32_t* integer,
    _Out_ uint32_t* fraction);

/**
 * @brief Work out the LCR_H value for line settings, with the FIFOs on.
 * @param line Settings to check.
 * @param value Receives the LCR_H value.
 * @return OS_EOK, OS_EINVALPARAMS for data bits, parity or stop bits out of
 *         range, or OS_ENOTSUPPORTED for RTS/CTS flow control, which this
 *         driver does not set up yet. The output is unchanged on failure.
 */
__EXTERN oserr_t
Pl011LineControl(
    _In_  const Pl011Line_t* line,
    _Out_ uint32_t*          value);

/**
 * @brief Set up a port from any state: turn it off, clear every interrupt,
 * apply the line settings, then turn on sending and receiving with the
 * receive causes enabled. With PL011_RATE_FIXED the divisor and the line
 * control are left as firmware set them, and only the fixed line is
 * accepted (OS_ENOTSUPPORTED for any other, before any write).
 * @param hardware Port with a mapped window and a known clock rate, or
 *                 PL011_RATE_FIXED.
 * @param line Settings to use. Checked before any register is written.
 * @return OS_EOK, a settings error from Pl011Divisor or Pl011LineControl, or
 *         a register write error.
 */
__EXTERN oserr_t
Pl011HardwareStart(
    _InOut_ Pl011Hardware_t*   hardware,
    _In_    const Pl011Line_t* line);

/**
 * @brief Change the line settings of a running port. With PL011_RATE_FIXED
 * only the fixed line is accepted, and nothing is written.
 * Order, from the TRM: wait until the transmit FIFO is empty and the last
 * byte has left, take what is in the receive FIFO, turn the port off,
 * empty the FIFOs, write the divisor and LCR_H, turn the port back on.
 * Bytes still in the transmit queue are sent later with the new settings.
 * @param hardware Running port.
 * @param line New settings. Checked before any register is written.
 * @param receive Queue that takes the bytes left in the receive FIFO.
 * Received bytes are taken while the transmit FIFO empties. The module lock
 * is held for that wait, which is about 66 byte times plus 1 ms at most.
 * @return OS_EOK, a settings error, OS_ETIMEOUT when the transmit FIFO did
 *         not empty in time, or a register write error. The old settings
 *         stay in use on failure. After a failed write with the port off,
 *         they are written back and the port is turned on again.
 */
__EXTERN oserr_t
Pl011HardwareSetLine(
    _InOut_ Pl011Hardware_t*   hardware,
    _In_    const Pl011Line_t* line,
    _InOut_ Pl011Buffer_t*     receive);

/**
 * @brief Turn the port off and silence every interrupt cause.
 * Every write is attempted, even after one fails.
 * @param hardware Port with a mapped window.
 * @return OS_EOK, or the first register write error.
 */
__EXTERN oserr_t
Pl011HardwareStop(
    _InOut_ Pl011Hardware_t* hardware);

/**
 * @brief Move received bytes from the receive FIFO into the queue.
 * Bytes with a framing or parity error are kept and counted. A break is
 * counted and dropped, since it is not a byte. An overrun is counted. A byte
 * that does not fit in the queue is counted as dropped.
 * @param hardware Running port.
 * @param receive Queue for the bytes.
 * @return Number of bytes added to the queue.
 */
__EXTERN uint32_t
Pl011HardwareReceive(
    _InOut_ Pl011Hardware_t* hardware,
    _InOut_ Pl011Buffer_t*   receive);

/**
 * @brief Move bytes from the queue into the transmit FIFO until either is
 * full or empty. Enables the transmit cause in Mask while bytes are left in
 * the queue, and disables it once the queue is empty.
 * @param hardware Running port.
 * @param transmit Queue of bytes to send.
 * @return OS_EOK, or a register write error. Bytes written before the error
 *         have left the queue.
 */
__EXTERN oserr_t
Pl011HardwareTransmit(
    _InOut_ Pl011Hardware_t* hardware,
    _InOut_ Pl011Buffer_t*   transmit);

/**
 * @brief Write Mask to IMSC, which turns the wanted causes back on after the
 * fast handler turned them all off.
 * @param hardware Running port.
 * @return OS_EOK, or the register write error.
 */
__EXTERN oserr_t
Pl011HardwareUnmask(
    _InOut_ Pl011Hardware_t* hardware);

#endif //!__PL011_HARDWARE_H__
