/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Line requests on the registers of a Broadcom STB GPIO block. The layout
 * follows Linux's drivers/gpio/gpio-brcmstb.c:
 *
 * - The block is a row of banks, GIO_BANK_SIZE (0x20) bytes each. Bank b
 *   starts at b * 0x20 in the register window.
 * - "brcm,gpio-bank-widths" gives the number of lines of each bank. The
 *   device tree still numbers 32 lines per bank, so line n is bit (n % 32) of
 *   bank (n / 32). gio_aon of a Compute Module 5 has widths <17 6>: lines 0
 *   to 16 in bank 0, and lines 32 to 37 in bank 1.
 * - DATA holds the level an output drives. Reading it gives the level on
 *   the line. IODIR has a 1 for an input and a 0 for an output.
 *
 * Every change is a read, a change of one bit, and a write of the same
 * register. Nothing is cached, because the boot firmware set up most lines
 * and still relies on them, such as the RP1 run line on gio_aon (a
 * "gpio-hog" in the device tree). The Raspberry Pi trees mark the blocks
 * "brcm,gpio-direct" for the same reason. Reading DATA back gives line levels, not output
 * levels. An output that something outside pulls to the other level would
 * be written back at that level by a change to another line of its bank.
 * Linux's driver with "brcm,gpio-direct" has the same limit. ODEN is never
 * written, so every output keeps the drive mode the firmware gave it.
 *
 * The caller serializes the requests for one block. Nothing here calls
 * deviced, so these functions are safe in a GPIO request handler.
 */

#include <ddk/utils.h>
#include <string.h>

#include "gio.h"

// Width of every GIO register in bytes.
#define __REGISTER_WIDTH 4U

oserr_t
GioDescribe(
    _InOut_ GioBlock_t*                 block,
    _In_    const DeviceFirmwareNode_t* node)
{
    const uint8_t* widths;
    uint32_t       length;
    uint32_t       count;
    uint32_t       parsed[GIO_MAX_BANKS];

    widths = DeviceFirmwareNodeProperty(node, "brcm,gpio-bank-widths", &length);
    if (widths == NULL) {
        ERROR("BRCMSTB-GPIO %u: the firmware node has no brcm,gpio-bank-widths", block->DeviceId);
        return OS_ENOTSUPPORTED;
    }

    if (length == 0 || (length % 4) != 0) {
        ERROR("BRCMSTB-GPIO %u: brcm,gpio-bank-widths has length %u, expected a multiple of 4",
              block->DeviceId, length);
        return OS_EINVALPARAMS;
    }

    count = length / 4;
    if (count > GIO_MAX_BANKS) {
        ERROR("BRCMSTB-GPIO %u: the block has %u banks, at most %u are supported",
              block->DeviceId, count, GIO_MAX_BANKS);
        return OS_ENOTSUPPORTED;
    }

    // The cells are big-endian, as every device tree value.
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* cell = widths + (i * 4);

        parsed[i] = ((uint32_t)cell[0] << 24) | ((uint32_t)cell[1] << 16) |
                    ((uint32_t)cell[2] << 8) | (uint32_t)cell[3];
        if (parsed[i] == 0 || parsed[i] > GIO_LINES_PER_BANK) {
            ERROR("BRCMSTB-GPIO %u: bank %u has width %u, expected 1 to %u",
                  block->DeviceId, i, parsed[i], GIO_LINES_PER_BANK);
            return OS_EINVALPARAMS;
        }
    }

    block->BankCount = count;
    memcpy(&block->BankWidths[0], &parsed[0], count * sizeof(uint32_t));
    return OS_EOK;
}

oserr_t
GioAttach(
    _InOut_ GioBlock_t* block,
    _In_    DeviceIo_t* registers)
{
    size_t needed = (size_t)block->BankCount * GIO_BANK_SIZE;

    if (registers->Type != DeviceIoMemoryBased || registers->Access.Memory.Length < needed) {
        ERROR("BRCMSTB-GPIO %u: the device needs a memory register window of %zu bytes (type %u, length %zu)",
              block->DeviceId, needed, registers->Type,
              registers->Type == DeviceIoMemoryBased ? registers->Access.Memory.Length : 0);
        return OS_ENOTSUPPORTED;
    }

    block->Registers = registers;
    return OS_EOK;
}

// Splits a device tree line number into its bank and bit. Fails for a line
// past the width of its bank, or in a bank the block does not have.
static oserr_t
__Locate(
    _In_  GioBlock_t* block,
    _In_  uint32_t    line,
    _Out_ uint32_t*   bank,
    _Out_ uint32_t*   bit)
{
    uint32_t lineBank = line / GIO_LINES_PER_BANK;
    uint32_t lineBit = line % GIO_LINES_PER_BANK;

    if (lineBank >= block->BankCount || lineBit >= block->BankWidths[lineBank]) {
        ERROR("BRCMSTB-GPIO %u: line %u is not a line of this block", block->DeviceId, line);
        return OS_EINVALPARAMS;
    }

    *bank = lineBank;
    *bit = lineBit;
    return OS_EOK;
}

static uint32_t
__Read(
    _In_ GioBlock_t* block,
    _In_ uint32_t    bank,
    _In_ uint32_t    reg)
{
    return (uint32_t)DeviceIoRead(block->Registers, (bank * GIO_BANK_SIZE) + reg, __REGISTER_WIDTH);
}

// Changes one bit of a register and leaves the others as they read.
static oserr_t
__WriteBit(
    _In_ GioBlock_t* block,
    _In_ uint32_t    bank,
    _In_ uint32_t    reg,
    _In_ uint32_t    bit,
    _In_ uint32_t    set)
{
    uint32_t value = __Read(block, bank, reg);
    oserr_t  oserr;

    if (set) {
        value |= 1U << bit;
    } else {
        value &= ~(1U << bit);
    }

    oserr = DeviceIoWrite(block->Registers, (bank * GIO_BANK_SIZE) + reg, value, __REGISTER_WIDTH);
    if (oserr != OS_EOK) {
        ERROR("BRCMSTB-GPIO %u: writing register 0x%x of bank %u failed: %u", block->DeviceId, reg, bank, oserr);
        return oserr;
    }
    return OS_EOK;
}

oserr_t
GioSetDirection(
    _In_ GioBlock_t* block,
    _In_ uint32_t    line,
    _In_ int         output,
    _In_ uint32_t    value)
{
    uint32_t bank;
    uint32_t bit;
    oserr_t  oserr;

    if (value > 1 || (!output && value != 0)) {
        return OS_EINVALPARAMS;
    }

    oserr = __Locate(block, line, &bank, &bit);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (!output) {
        return __WriteBit(block, bank, GIO_REGISTER_IODIR, bit, 1);
    }

    // The level goes in first. An input ignores DATA, so the line shows the
    // new level the moment it becomes an output.
    oserr = __WriteBit(block, bank, GIO_REGISTER_DATA, bit, value);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return __WriteBit(block, bank, GIO_REGISTER_IODIR, bit, 0);
}

oserr_t
GioSetValue(
    _In_ GioBlock_t* block,
    _In_ uint32_t    line,
    _In_ uint32_t    value)
{
    uint32_t bank;
    uint32_t bit;
    oserr_t  oserr;

    if (value > 1) {
        return OS_EINVALPARAMS;
    }

    oserr = __Locate(block, line, &bank, &bit);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The GPIO contract says a set fails on an input. deviced sets the
    // direction of a line before it changes its level.
    if (__Read(block, bank, GIO_REGISTER_IODIR) & (1U << bit)) {
        ERROR("BRCMSTB-GPIO %u: line %u is an input, its level cannot be set", block->DeviceId, line);
        return OS_EPERMISSIONS;
    }
    return __WriteBit(block, bank, GIO_REGISTER_DATA, bit, value);
}

oserr_t
GioGetValue(
    _In_  GioBlock_t* block,
    _In_  uint32_t    line,
    _Out_ uint32_t*   value)
{
    uint32_t bank;
    uint32_t bit;
    oserr_t  oserr;

    oserr = __Locate(block, line, &bank, &bit);
    if (oserr != OS_EOK) {
        return oserr;
    }

    *value = (__Read(block, bank, GIO_REGISTER_DATA) >> bit) & 1U;
    return OS_EOK;
}
