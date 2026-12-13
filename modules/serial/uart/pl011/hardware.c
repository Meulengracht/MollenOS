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
 * Register work on one PL011 port. See hardware.h.
 */

#include <ddk/time.h>
#include <ddk/utils.h>

#include "hardware.h"
#include "registers.h"

// The receive causes stay enabled while the port runs. RT covers bytes that
// arrive too slowly to reach the FIFO level.
#define __RECEIVE_CAUSES (PL011_INT_RX | PL011_INT_RT)

// Longest byte on the wire: 1 start bit, 8 data bits, 1 parity bit and 2
// stop bits.
#define __MAX_BITS_PER_BYTE 12U

// Bytes that can be waiting to leave: a 32-byte FIFO (r1p5) and the byte in
// the shift register.
#define __MAX_BYTES_IN_FLIGHT 33U

// Time between two looks at FR while waiting for the transmit FIFO to empty,
// and the extra time on top of the computed send time.
#define __DRAIN_POLL_US   50U
#define __DRAIN_MARGIN_US 1000U

void
Pl011LineDefault(
    _Out_ Pl011Line_t* line)
{
    line->BaudRate = PL011_DEFAULT_BAUD_RATE;
    line->DataBits = PL011_DEFAULT_DATA_BITS;
    line->Parity = PL011_PARITY_NONE;
    line->StopBits = PL011_DEFAULT_STOP_BITS;
    line->FlowControl = PL011_FLOW_CONTROL_NONE;
}

oserr_t
Pl011Divisor(
    _In_  uint64_t  clockRate,
    _In_  uint32_t  baudRate,
    _Out_ uint32_t* integer,
    _Out_ uint32_t* fraction)
{
    uint64_t divisor;

    if (baudRate == 0) {
        return OS_EINVALPARAMS;
    }

    // The divisor in 64ths is UARTCLK * 64 / (16 * baud), which is
    // UARTCLK * 4 / baud. Adding half the baud rate first rounds it to the
    // nearest 64th. A 64-bit clock below 2^61 cannot overflow here.
    divisor = (clockRate * 4U + baudRate / 2U) / baudRate;
    if ((divisor >> PL011_FBRD_BITS) == 0 || (divisor >> PL011_FBRD_BITS) > PL011_IBRD_MAX) {
        return OS_ENOTSUPPORTED;
    }

    // The TRM allows no fraction with the largest whole part.
    if ((divisor >> PL011_FBRD_BITS) == PL011_IBRD_MAX && (divisor & PL011_FBRD_MASK) != 0) {
        return OS_ENOTSUPPORTED;
    }

    *integer = (uint32_t)(divisor >> PL011_FBRD_BITS);
    *fraction = (uint32_t)(divisor & PL011_FBRD_MASK);
    return OS_EOK;
}

oserr_t
Pl011LineControl(
    _In_  const Pl011Line_t* line,
    _Out_ uint32_t*          value)
{
    uint32_t control = PL011_LCR_H_FEN;

    if (line->DataBits < PL011_MIN_DATA_BITS || line->DataBits > PL011_MAX_DATA_BITS) {
        return OS_EINVALPARAMS;
    }
    if (line->StopBits != 1U && line->StopBits != 2U) {
        return OS_EINVALPARAMS;
    }

    // The flow control lines are not part of the pin setup that deviced
    // does for this port, so they cannot be used yet.
    if (line->FlowControl == PL011_FLOW_CONTROL_RTS_CTS) {
        return OS_ENOTSUPPORTED;
    }
    if (line->FlowControl != PL011_FLOW_CONTROL_NONE) {
        return OS_EINVALPARAMS;
    }

    switch (line->Parity) {
        case PL011_PARITY_NONE:
            break;
        case PL011_PARITY_ODD:
            control |= PL011_LCR_H_PEN;
            break;
        case PL011_PARITY_EVEN:
            control |= PL011_LCR_H_PEN | PL011_LCR_H_EPS;
            break;
        default:
            return OS_EINVALPARAMS;
    }

    if (line->StopBits == 2U) {
        control |= PL011_LCR_H_STP2;
    }

    // WLEN counts from 5 data bits (0) to 8 data bits (3).
    control |= (line->DataBits - PL011_MIN_DATA_BITS) << PL011_LCR_H_WLEN_SHIFT;
    *value = control;
    return OS_EOK;
}

static uint32_t
__Read(
    _In_ Pl011Hardware_t* hardware,
    _In_ uint32_t         offset)
{
    return (uint32_t)DeviceIoRead(hardware->Registers, offset, PL011_REGISTER_SIZE);
}

static oserr_t
__Write(
    _In_ Pl011Hardware_t* hardware,
    _In_ uint32_t         offset,
    _In_ uint32_t         value)
{
    oserr_t status;

    status = DeviceIoWrite(hardware->Registers, offset, value, PL011_REGISTER_SIZE);
    if (status != OS_EOK) {
        ERROR("PL011: writing 0x%x to register 0x%x failed: %u", value, offset, status);
    }
    return status;
}

// Writes the divisor and line control of checked settings, with the port
// turned off. The LCR_H write must come last, since it is what makes the
// port take the new divisor. FEN is cleared first to empty both FIFOs.
static oserr_t
__ProgramLine(
    _In_ Pl011Hardware_t* hardware,
    _In_ uint32_t         integer,
    _In_ uint32_t         fraction,
    _In_ uint32_t         control)
{
    oserr_t status;

    status = __Write(hardware, PL011_LCR_H, control & ~PL011_LCR_H_FEN);
    if (status != OS_EOK) {
        return status;
    }

    status = __Write(hardware, PL011_IBRD, integer);
    if (status != OS_EOK) {
        return status;
    }

    status = __Write(hardware, PL011_FBRD, fraction);
    if (status != OS_EOK) {
        return status;
    }
    return __Write(hardware, PL011_LCR_H, control);
}

// Turns sending and receiving back on. RTS is driven so that a device which
// watches it sees the port as ready.
static oserr_t
__Enable(
    _In_ Pl011Hardware_t* hardware)
{
    return __Write(hardware, PL011_CR, PL011_CR_UARTEN | PL011_CR_TXE | PL011_CR_RXE | PL011_CR_RTS);
}

// Tells whether line settings are the fixed line of a port without a clock
// (PL011_RATE_FIXED): the default line.
static int
__IsFixedLine(
    _In_ const Pl011Line_t* line)
{
    Pl011Line_t fixed;

    Pl011LineDefault(&fixed);
    return line->BaudRate == fixed.BaudRate && line->DataBits == fixed.DataBits &&
        line->Parity == fixed.Parity && line->StopBits == fixed.StopBits &&
        line->FlowControl == fixed.FlowControl;
}

// Checks line settings and works out their register values. Writes nothing.
static oserr_t
__CheckLine(
    _In_  const Pl011Hardware_t* hardware,
    _In_  const Pl011Line_t*     line,
    _Out_ uint32_t*              integer,
    _Out_ uint32_t*              fraction,
    _Out_ uint32_t*              control)
{
    oserr_t status;

    status = Pl011LineControl(line, control);
    if (status != OS_EOK) {
        return status;
    }
    return Pl011Divisor(hardware->ClockRate, line->BaudRate, integer, fraction);
}

oserr_t
Pl011HardwareStart(
    _InOut_ Pl011Hardware_t*   hardware,
    _In_    const Pl011Line_t* line)
{
    uint32_t integer = 0;
    uint32_t fraction = 0;
    uint32_t control = 0;
    oserr_t  status;

    if (hardware->Rate == PL011_RATE_FIXED) {
        if (!__IsFixedLine(line)) {
            ERROR("PL011: a port without a clock only runs at its fixed line, not at %u baud, %u data bits, "
                "parity %u, %u stop bits", line->BaudRate, line->DataBits, line->Parity, line->StopBits);
            return OS_ENOTSUPPORTED;
        }
    } else {
        status = __CheckLine(hardware, line, &integer, &fraction, &control);
        if (status != OS_EOK) {
            ERROR("PL011: line settings %u baud, %u data bits, parity %u, %u stop bits cannot be used with a %llu Hz "
                "clock: %u", line->BaudRate, line->DataBits, line->Parity, line->StopBits,
                (unsigned long long)hardware->ClockRate, status);
            return status;
        }
    }

    // The firmware or an earlier driver may have left the port running with
    // causes enabled. Turn it off and silence it before anything else.
    hardware->Mask = 0;
    status = Pl011HardwareStop(hardware);
    if (status != OS_EOK) {
        return status;
    }

    // A port without a clock keeps the divisor and line control firmware
    // left. Writing LCR_H would also make it take the divisor again.
    if (hardware->Rate != PL011_RATE_FIXED) {
        status = __ProgramLine(hardware, integer, fraction, control);
        if (status != OS_EOK) {
            return status;
        }
    }

    // Interrupt when the FIFOs are half full (receive) or half empty
    // (transmit), which leaves time to react before they overflow or run dry.
    status = __Write(hardware, PL011_IFLS, PL011_IFLS_HALF | (PL011_IFLS_HALF << PL011_IFLS_RX_SHIFT));
    if (status != OS_EOK) {
        return status;
    }

    status = __Enable(hardware);
    if (status != OS_EOK) {
        return status;
    }

    hardware->Line = *line;
    hardware->Mask = __RECEIVE_CAUSES;
    return Pl011HardwareUnmask(hardware);
}

// Waits until the transmit FIFO is empty and the shift register has sent its
// last bit. The time allowed is twice what the most bytes in flight take at
// the current baud rate, plus a margin. The fast handler has nothing unmasked
// to wake the module while this runs, so received bytes are taken here on
// every look, or the receive FIFO could fill up and lose bytes.
static oserr_t
__WaitTransmitDone(
    _In_    Pl011Hardware_t* hardware,
    _InOut_ Pl011Buffer_t*   receive)
{
    uint64_t timeUs;
    uint64_t polls;
    uint32_t flags;
    oserr_t  status;

    timeUs = ((uint64_t)__MAX_BYTES_IN_FLIGHT * __MAX_BITS_PER_BYTE * USEC_PER_SEC * 2U) /
        hardware->Line.BaudRate + __DRAIN_MARGIN_US;
    polls = timeUs / __DRAIN_POLL_US + 1U;

    for (uint64_t i = 0; i < polls; i++) {
        (void)Pl011HardwareReceive(hardware, receive);
        flags = __Read(hardware, PL011_FR);
        if ((flags & PL011_FR_TXFE) && !(flags & PL011_FR_BUSY)) {
            return OS_EOK;
        }

        status = DDKStallUs(__DRAIN_POLL_US);
        if (status != OS_EOK) {
            ERROR("PL011: waiting for the transmit FIFO failed: %u", status);
            return status;
        }
    }

    WARNING("PL011: the transmit FIFO did not empty within %llu us (FR 0x%x)",
        (unsigned long long)timeUs, __Read(hardware, PL011_FR));
    return OS_ETIMEOUT;
}

// Puts the old settings back and turns the port on again, after a line change
// failed with the port already off. The old settings were in use, so they
// pass the checks. A failure here is logged, and the port then stays off.
static void
__RestoreLine(
    _In_ Pl011Hardware_t* hardware)
{
    uint32_t integer;
    uint32_t fraction;
    uint32_t control;
    oserr_t  status;

    status = __CheckLine(hardware, &hardware->Line, &integer, &fraction, &control);
    if (status != OS_EOK) {
        ERROR("PL011: putting the old line settings back failed, the port stays off: %u", status);
    }

    status = __ProgramLine(hardware, integer, fraction, control);
    if (status != OS_EOK) {
        ERROR("PL011: putting the old line settings back failed, the port stays off: %u", status);
    }

    status = __Enable(hardware);
    if (status != OS_EOK) {
        ERROR("PL011: putting the old line settings back failed, the port stays off: %u", status);
    }
}

oserr_t
Pl011HardwareSetLine(
    _InOut_ Pl011Hardware_t*   hardware,
    _In_    const Pl011Line_t* line,
    _InOut_ Pl011Buffer_t*     receive)
{
    uint32_t integer;
    uint32_t fraction;
    uint32_t control;
    oserr_t  status;

    // A port without a clock has no other line to change to.
    if (hardware->Rate == PL011_RATE_FIXED) {
        return __IsFixedLine(line) ? OS_EOK : OS_ENOTSUPPORTED;
    }

    status = __CheckLine(hardware, line, &integer, &fraction, &control);
    if (status != OS_EOK) {
        return status;
    }

    // Clearing FEN below empties the receive FIFO. The wait takes its bytes
    // on every look, the last one just before it returns.
    status = __WaitTransmitDone(hardware, receive);
    if (status != OS_EOK) {
        return status;
    }

    status = __Write(hardware, PL011_CR, 0);
    if (status != OS_EOK) {
        return status;
    }

    status = __ProgramLine(hardware, integer, fraction, control);
    if (status != OS_EOK) {
        __RestoreLine(hardware);
        return status;
    }
    
    status = __Enable(hardware);
    if (status != OS_EOK) {
        __RestoreLine(hardware);
        return status;
    }
    
    hardware->Line = *line;
    return OS_EOK;
}

oserr_t
Pl011HardwareStop(
    _InOut_ Pl011Hardware_t* hardware)
{
    oserr_t first = OS_EOK;
    oserr_t status;

    // Mask the causes before turning the port off, so it cannot raise the
    // line in between. Each write is tried even if an earlier one failed.
    status = __Write(hardware, PL011_IMSC, 0);
    if (status != OS_EOK) {
        first = status;
    }

    status = __Write(hardware, PL011_CR, 0);
    if (status != OS_EOK && first == OS_EOK) {
        first = status;
    }

    status = __Write(hardware, PL011_ICR, PL011_ICR_ALL);
    if (status != OS_EOK && first == OS_EOK) {
        first = status;
    }
    return first;
}

uint32_t
Pl011HardwareReceive(
    _InOut_ Pl011Hardware_t* hardware,
    _InOut_ Pl011Buffer_t*   receive)
{
    Pl011Counters_t* counters = &hardware->Counters;
    uint32_t         added = 0;
    uint32_t         value;

    // Each DR read takes one byte from the FIFO, so this loop always ends:
    // the FIFO empties faster than the wire can fill it.
    while (!(__Read(hardware, PL011_FR) & PL011_FR_RXFE)) {
        value = __Read(hardware, PL011_DR);

        // An overrun belongs to this byte, which itself arrived fine. Bytes
        // after it were lost inside the hardware.
        if (value & PL011_DR_OE) {
            counters->Overruns++;
        }

        // A break is the line held low, not a byte. The zero data that comes
        // with it is not passed on.
        if (value & PL011_DR_BE) {
            counters->Breaks++;
            continue;
        }

        if (value & PL011_DR_FE) {
            counters->FramingErrors++;
        }
        if (value & PL011_DR_PE) {
            counters->ParityErrors++;
        }

        if (Pl011BufferPush(receive, (uint8_t)(value & PL011_DR_DATA_MASK)) != OS_EOK) {
            counters->Dropped++;
            continue;
        }
        counters->Received++;
        added++;
    }
    return added;
}

oserr_t
Pl011HardwareTransmit(
    _InOut_ Pl011Hardware_t* hardware,
    _InOut_ Pl011Buffer_t*   transmit)
{
    oserr_t status;

    while (Pl011BufferCount(transmit) != 0 && !(__Read(hardware, PL011_FR) & PL011_FR_TXFF)) {
        status = __Write(hardware, PL011_DR, Pl011BufferPeek(transmit));
        if (status != OS_EOK) {
            return status;
        }
        Pl011BufferDrop(transmit);
        hardware->Counters.Sent++;
    }

    // The transmit cause fires when the FIFO falls to its level. With bytes
    // left the FIFO is full here, so it will cross the level and interrupt.
    // With none left, the cause would only fire for nothing.
    if (Pl011BufferCount(transmit) != 0) {
        hardware->Mask |= PL011_INT_TX;
    } else {
        hardware->Mask &= ~PL011_INT_TX;
    }
    return OS_EOK;
}

oserr_t
Pl011HardwareUnmask(
    _InOut_ Pl011Hardware_t* hardware)
{
    return __Write(hardware, PL011_IMSC, hardware->Mask);
}
