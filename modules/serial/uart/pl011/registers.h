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
 * Registers of the Arm PrimeCell UART (PL011). Every register is 32 bits wide
 * and sits at the offset given here from the start of the register window.
 * Reference: Arm PrimeCell UART (PL011) Technical Reference Manual, r1p5
 * (DDI 0183G), chapter 3.
 */

#ifndef __PL011_REGISTERS_H__
#define __PL011_REGISTERS_H__

// Size of each register access in bytes.
#define PL011_REGISTER_SIZE 4U

// The registers below end at ICR. The window must reach at least that far.
#define PL011_WINDOW_MINIMUM_LENGTH (PL011_ICR + PL011_REGISTER_SIZE)

// DR, the data register. A write queues one byte for sending. A read takes
// one received byte from the receive FIFO, with its error flags above it:
// bit 8 (FE) no valid stop bit, bit 9 (PE) wrong parity, bit 10 (BE) the line
// was held low for longer than one whole byte (a break), and bit 11 (OE) the
// receive FIFO was full, so bytes after this one were lost.
#define PL011_DR             0x000U
#define PL011_DR_DATA_MASK   0x0ffU
#define PL011_DR_FE          (1U << 8)
#define PL011_DR_PE          (1U << 9)
#define PL011_DR_BE          (1U << 10)
#define PL011_DR_OE          (1U << 11)

// FR, the flag register (read only). Bit 3 (BUSY) is set while a byte is
// being sent, bit 4 (RXFE) while the receive FIFO is empty, bit 5 (TXFF)
// while the transmit FIFO is full, and bit 7 (TXFE) once the transmit FIFO
// is empty.
#define PL011_FR             0x018U
#define PL011_FR_BUSY        (1U << 3)
#define PL011_FR_RXFE        (1U << 4)
#define PL011_FR_TXFF        (1U << 5)
#define PL011_FR_TXFE        (1U << 7)

// IBRD and FBRD, the baud rate divisor. The port divides its reference clock
// (UARTCLK) by 16 times the divisor. IBRD holds the whole part (16 bits) and
// FBRD the fraction in 64ths (6 bits). A new divisor takes effect with the
// next write to LCR_H.
#define PL011_IBRD           0x024U
#define PL011_FBRD           0x028U
#define PL011_IBRD_MAX       0xffffU
#define PL011_FBRD_BITS      6U
#define PL011_FBRD_MASK      0x3fU

// LCR_H, the line control register. Bit 1 (PEN) enables parity, bit 2 (EPS)
// selects even parity, bit 3 (STP2) sends two stop bits, bit 4 (FEN) enables
// the FIFOs and bits 6:5 (WLEN) select 5 (0) to 8 (3) data bits. Clearing
// FEN empties both FIFOs.
#define PL011_LCR_H          0x02cU
#define PL011_LCR_H_PEN      (1U << 1)
#define PL011_LCR_H_EPS      (1U << 2)
#define PL011_LCR_H_STP2     (1U << 3)
#define PL011_LCR_H_FEN      (1U << 4)
#define PL011_LCR_H_WLEN_SHIFT 5U

// CR, the control register. Bit 0 (UARTEN) turns the port on, bit 8 (TXE)
// enables sending, bit 9 (RXE) enables receiving, bit 11 (RTS) drives the
// RTS line, bit 14 (RTSEN) lets the receive FIFO drive RTS, and bit 15
// (CTSEN) pauses sending while CTS is not asserted. The TRM asks for the port
// to be turned off before LCR_H, IBRD or FBRD change.
#define PL011_CR             0x030U
#define PL011_CR_UARTEN      (1U << 0)
#define PL011_CR_TXE         (1U << 8)
#define PL011_CR_RXE         (1U << 9)
#define PL011_CR_RTS         (1U << 11)
#define PL011_CR_RTSEN       (1U << 14)
#define PL011_CR_CTSEN       (1U << 15)

// IFLS, the FIFO level select. Bits 2:0 pick the transmit level and bits 5:3
// the receive level at which the FIFO interrupts: 0 for 1/8 full, 1 for 1/4,
// 2 for 1/2, 3 for 3/4 and 4 for 7/8. The transmit interrupt fires when the
// FIFO falls to its level, the receive interrupt when it reaches its level.
#define PL011_IFLS           0x034U
#define PL011_IFLS_HALF      2U
#define PL011_IFLS_RX_SHIFT  3U

// IMSC, the interrupt mask, and MIS, the masked interrupt status. A set bit
// in IMSC lets the cause raise the interrupt line. Bit 4 (RX) fires when the
// receive FIFO reaches its level, bit 5 (TX) when the transmit FIFO falls to
// its level, and bit 6 (RT) when received bytes have waited in the FIFO for
// 32 bit periods without more arriving.
#define PL011_IMSC           0x038U
#define PL011_MIS            0x040U
#define PL011_INT_RX         (1U << 4)
#define PL011_INT_TX         (1U << 5)
#define PL011_INT_RT         (1U << 6)

// ICR, the interrupt clear register (write only). Writing a 1 clears that
// cause. Bits 10:0 cover every cause.
#define PL011_ICR            0x044U
#define PL011_ICR_ALL        0x7ffU

#endif //!__PL011_REGISTERS_H__
