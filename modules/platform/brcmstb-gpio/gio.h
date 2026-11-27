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
 * The registers of one Broadcom STB GPIO block ("brcm,brcmstb-gpio"), such
 * as gio and gio_aon of the BCM2712. See gio.c.
 */

#ifndef __BRCMSTB_GPIO_GIO_H__
#define __BRCMSTB_GPIO_GIO_H__

#include <ddk/devices/firmware-node.h>
#include <ddk/io.h>
#include <os/osdefs.h>

// Each bank has 32 line numbers in the device tree, even when fewer lines
// exist. Line n is bit (n % 32) of bank (n / 32).
#define GIO_LINES_PER_BANK 32U

// Register block of one bank, and the registers the driver uses inside it.
// Linux's drivers/gpio/gpio-brcmstb.c has the same layout. The other
// registers of a bank (EC 0x0c, EI 0x10, MASK 0x14, LEVEL 0x18, STAT 0x1c)
// control interrupts and are never written.
#define GIO_BANK_SIZE      0x20U
#define GIO_REGISTER_ODEN  0x00U  // Open-drain enable, 1 = open drain. Never written.
#define GIO_REGISTER_DATA  0x04U  // Output level to drive, and the line level when read.
#define GIO_REGISTER_IODIR 0x08U  // Direction, 1 = input, 0 = output.

// Banks the driver accepts. The BCM2712 blocks have two.
#define GIO_MAX_BANKS 8U

/**
 * @brief Line layout and register window of one GPIO block.
 * BankWidths holds the number of lines of each bank, from the firmware
 * property "brcm,gpio-bank-widths". Registers is the acquired window, valid
 * from GioAttach until the caller releases it.
 */
typedef struct GioBlock {
    uuid_t      DeviceId;
    uint32_t    BankCount;
    uint32_t    BankWidths[GIO_MAX_BANKS];
    DeviceIo_t* Registers;
} GioBlock_t;

/**
 * @brief Read the bank layout of a block from its firmware node.
 *
 * @param block Block to fill. DeviceId must be set, Registers stays unchanged.
 * @param node Firmware node of the device.
 * @return OS_EOK, OS_ENOTSUPPORTED when "brcm,gpio-bank-widths" is missing or
 *         has more than GIO_MAX_BANKS banks, or OS_EINVALPARAMS when it is
 *         malformed or a bank width is not 1 to 32. The block is unchanged on
 *         failure.
 */
__EXTERN oserr_t
GioDescribe(
    _InOut_ GioBlock_t*                 block,
    _In_    const DeviceFirmwareNode_t* node);

/**
 * @brief Check that a register window covers every bank and attach it.
 *
 * @param block Block with its bank layout read.
 * @param registers Acquired memory window. Must stay valid while attached.
 * @return OS_EOK, or OS_ENOTSUPPORTED for a window that is not memory or is
 *         shorter than BankCount * GIO_BANK_SIZE bytes.
 */
__EXTERN oserr_t
GioAttach(
    _InOut_ GioBlock_t* block,
    _In_    DeviceIo_t* registers);

/**
 * @brief Set the direction of a line. For an output, the level is written
 * first and the direction second, so the line never shows the other level.
 * The caller serializes all calls for one block.
 *
 * @param block Attached block.
 * @param line Device tree line number.
 * @param output Nonzero for an output.
 * @param value Output level, 0 or 1. Must be 0 for an input.
 * @return OS_EOK, or OS_EINVALPARAMS for a line the block does not have or a
 *         bad value.
 */
__EXTERN oserr_t
GioSetDirection(
    _In_ GioBlock_t* block,
    _In_ uint32_t    line,
    _In_ int         output,
    _In_ uint32_t    value);

/**
 * @brief Drive an output line to a level.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a line the block does not have or a
 *         bad value, or OS_EPERMISSIONS when the line is an input.
 */
__EXTERN oserr_t
GioSetValue(
    _In_ GioBlock_t* block,
    _In_ uint32_t    line,
    _In_ uint32_t    value);

/**
 * @brief Read the level of a line, input or output.
 *
 * @param value Receives 0 or 1. Unchanged on failure.
 * @return OS_EOK, or OS_EINVALPARAMS for a line the block does not have.
 */
__EXTERN oserr_t
GioGetValue(
    _In_  GioBlock_t* block,
    _In_  uint32_t    line,
    _Out_ uint32_t*   value);

#endif //!__BRCMSTB_GPIO_GIO_H__
