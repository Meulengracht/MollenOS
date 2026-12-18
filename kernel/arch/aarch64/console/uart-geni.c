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
 * ARM64 early console: Qualcomm GENI serial engine in UART mode
 * Polled transmit only, one character per transfer. Firmware has set up the
 * clocks, pins, baud rate and 8N1 framing for its own debug console, and we
 * keep all of that. We never write the engine's configuration registers.
 *
 * How one character is sent:
 *   1. Wait until the transmit FIFO is empty.
 *   2. Clear the "command done" status left by the previous transfer.
 *   3. Write the transfer length (1) and start a transmit command.
 *   4. Write one FIFO word holding the character.
 *   5. Wait for "command done", then clear the status again.
 * The engine also raises status bits that would normally signal interrupts.
 * The console never enables an interrupt for them, but it clears the ones a
 * transfer sets, so the next transfer starts from a clean status.
 */

#include <arm64/mmio.h>
#include <arm64/platform.h>
#include "uart.h"

// Firmware revision register. Bits 15:8 name the protocol the serial engine
// runs. Protocol 2 is UART. Any other protocol means a different device.
#define GENI_FW_REVISION           0x068U
#define GENI_FW_PROTOCOL_SHIFT     8U
#define GENI_FW_PROTOCOL_MASK      0xffU
#define GENI_PROTOCOL_UART         2U

// Engine status. Bit 0 is set while a command runs on the main (transmit)
// sequencer.
#define GENI_STATUS                0x040U
#define GENI_STATUS_COMMAND_ACTIVE (1U << 0)

// Bit 0 selects DMA transfers instead of the FIFO. The console only writes
// the FIFO, so it can't use an engine left in DMA mode.
#define GENI_DMA_MODE              0x258U
#define GENI_DMA_MODE_ENABLED      (1U << 0)

// Number of characters the next transmit command sends.
#define GENI_UART_TX_LENGTH        0x270U

// Main sequencer command. The opcode sits in bits 31:27, and opcode 1 starts
// a UART transmit of GENI_UART_TX_LENGTH characters.
#define GENI_MAIN_COMMAND          0x600U
#define GENI_OPCODE_SHIFT          27U
#define GENI_OPCODE_START_TX       1U

// Main sequencer status and its write-1-to-clear register. "Done" is set when
// a command finishes. "Watermark" is set when the transmit FIFO drops below
// the watermark level firmware chose.
#define GENI_MAIN_IRQ_STATUS       0x610U
#define GENI_MAIN_IRQ_CLEAR        0x618U
#define GENI_IRQ_COMMAND_DONE      (1U << 0)
#define GENI_IRQ_TX_WATERMARK      (1U << 30)

// Transmit FIFO data, and its status with the number of words held in bits
// 27:0.
#define GENI_TX_FIFO               0x700U
#define GENI_TX_FIFO_STATUS        0x800U
#define GENI_TX_FIFO_WORDS_MASK    0x0fffffffU

// A FIFO word holds up to four 8-bit characters. Which byte the engine sends
// first depends on the packing firmware set up. With a length of 1 only one
// byte goes out, so the character is put in all four bytes. Then the right
// byte is sent in either packing order, and no packing setup is needed.
#define GENI_REPEAT_BYTE           0x01010101U

static uint32_t
__Read(
    _In_ volatile uint32_t* registers,
    _In_ unsigned int       offset)
{
    return registers[offset / ARM64_MMIO_REGISTER_SIZE];
}

static void
__Write(
    _In_ volatile uint32_t* registers,
    _In_ unsigned int       offset,
    _In_ uint32_t           value)
{
    registers[offset / ARM64_MMIO_REGISTER_SIZE] = value;
}

// Waits until (register & mask) == expected. Returns OS_ETIMEOUT if that does
// not happen within ARM64_UART_POLL_LIMIT reads.
static oserr_t
__WaitFor(
    _In_ volatile uint32_t* registers,
    _In_ unsigned int       offset,
    _In_ uint32_t           mask,
    _In_ uint32_t           expected)
{
    unsigned int attempts;

    for (attempts = 0; attempts < ARM64_UART_POLL_LIMIT; attempts++) {
        if ((__Read(registers, offset) & mask) == expected) {
            return OS_EOK;
        }
        __asm__ volatile("yield");
    }
    return OS_ETIMEOUT;
}

static oserr_t
__GeniPrepare(
    _In_ volatile uint32_t* registers)
{
    uint32_t protocol;
    oserr_t  status;

    // Firmware named this a GENI UART. Make sure the engine really runs the
    // UART protocol before writing any of its registers.
    protocol = (__Read(registers, GENI_FW_REVISION) >> GENI_FW_PROTOCOL_SHIFT) & GENI_FW_PROTOCOL_MASK;
    if (protocol != GENI_PROTOCOL_UART) {
        return OS_ENOTSUPPORTED;
    }

    if (__Read(registers, GENI_DMA_MODE) & GENI_DMA_MODE_ENABLED) {
        return OS_ENOTSUPPORTED;
    }

    // Firmware may still be sending its last characters. Starting a new
    // command now could cut them off, so wait for that command to finish.
    if (__Read(registers, GENI_STATUS) & GENI_STATUS_COMMAND_ACTIVE) {
        status = __WaitFor(registers, GENI_MAIN_IRQ_STATUS, GENI_IRQ_COMMAND_DONE, GENI_IRQ_COMMAND_DONE);
        if (status != OS_EOK) {
            return status;
        }
    }

    __Write(registers, GENI_MAIN_IRQ_CLEAR, GENI_IRQ_COMMAND_DONE | GENI_IRQ_TX_WATERMARK);
    return OS_EOK;
}

static oserr_t
__GeniPutCharacter(
    _In_ volatile uint32_t* registers,
    _In_ unsigned char      character)
{
    oserr_t status;

    // The previous transfer has finished, so the FIFO normally is empty
    // already. Wait for it anyway, so the new word always has room.
    status = __WaitFor(registers, GENI_TX_FIFO_STATUS, GENI_TX_FIFO_WORDS_MASK, 0);
    if (status != OS_EOK) {
        return status;
    }

    // Clear the old "done" first, so the wait below only sees this transfer.
    __Write(registers, GENI_MAIN_IRQ_CLEAR, GENI_IRQ_COMMAND_DONE | GENI_IRQ_TX_WATERMARK);
    __Write(registers, GENI_UART_TX_LENGTH, 1);
    __Write(registers, GENI_MAIN_COMMAND, GENI_OPCODE_START_TX << GENI_OPCODE_SHIFT);
    __Write(registers, GENI_TX_FIFO, character * GENI_REPEAT_BYTE);
    __asm__ volatile("dsb sy" ::: "memory");

    status = __WaitFor(registers, GENI_MAIN_IRQ_STATUS, GENI_IRQ_COMMAND_DONE, GENI_IRQ_COMMAND_DONE);
    if (status != OS_EOK) {
        return status;
    }
    __Write(registers, GENI_MAIN_IRQ_CLEAR, GENI_IRQ_COMMAND_DONE | GENI_IRQ_TX_WATERMARK);
    return OS_EOK;
}

const struct Arm64UartOperations g_arm64UartGeni = {
    .Prepare = __GeniPrepare,
    .PutCharacter = __GeniPutCharacter
};
