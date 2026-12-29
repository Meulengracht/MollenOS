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
 * MMC and eMMC commands and the fields of their arguments and responses.
 * Names in the comments are those of the JEDEC eMMC standard (JESD84-B51),
 * so a reader can look each one up. Section numbers in parentheses refer to
 * that document.
 *
 * Only MMC values live here. SD values are in sd_commands.h. Some opcodes have
 * another meaning on SD (opcode 8 is SEND_EXT_CSD here and SEND_IF_COND on
 * SD, opcode 6 is SWITCH here and SWITCH_FUNC on SD), so every name carries
 * the MMC_ prefix and the MMC command name.
 */

#ifndef __MMC_COMMANDS_H__
#define __MMC_COMMANDS_H__

#include <os/osdefs.h>

// Command opcodes (6.10.4).
// CMD0 GO_IDLE_STATE: reset the device to the idle state. No response.
#define MMC_CMD_GO_IDLE_STATE        0U
// CMD1 SEND_OP_COND: start power up and report the OCR. R3.
#define MMC_CMD_SEND_OP_COND         1U
// CMD2 ALL_SEND_CID: the device sends its identification register (CID). R2.
#define MMC_CMD_ALL_SEND_CID         2U
// CMD3 SET_RELATIVE_ADDR: the host gives the device its relative address. R1.
#define MMC_CMD_SET_RELATIVE_ADDR    3U
// CMD6 SWITCH: write one byte of the EXT_CSD. R1b, no data.
#define MMC_CMD_SWITCH               6U
// CMD7 SELECT/DESELECT_CARD: select the device with this relative address. R1b.
#define MMC_CMD_SELECT_CARD          7U
// CMD8 SEND_EXT_CSD: the device sends its 512-byte EXT_CSD as a data read. R1.
#define MMC_CMD_SEND_EXT_CSD         8U
// CMD9 SEND_CSD: the device sends its card specific data register (CSD). R2.
#define MMC_CMD_SEND_CSD             9U
// CMD13 SEND_STATUS: the device sends its card status. R1.
#define MMC_CMD_SEND_STATUS          13U
// CMD16 SET_BLOCKLEN: set the block length of a byte addressed device. R1.
#define MMC_CMD_SET_BLOCKLEN         16U
// CMD21 SEND_TUNING_BLOCK: the device sends a fixed bit pattern on the data
// lines, which the host reads to find its sampling point. Only valid at
// HS200 timing. R1. The card layer sends it as a tuning request
// (SDDataTuning in host.h), and the host repeats it as often as it needs.
#define MMC_CMD_SEND_TUNING_BLOCK_HS200 21U

// Size of the CMD21 tuning block in bytes: 128 on eight data lines, 64 on
// four. HS200 does not run on one line.
#define MMC_TUNING_BLOCK_SIZE_8_LINES 128U
#define MMC_TUNING_BLOCK_SIZE_4_LINES 64U

// Size of one sector in bytes. Sector addressed devices always use it, and
// setup sets byte addressed devices to it with CMD16.
#define MMC_SECTOR_SIZE 512U

// Size of the EXT_CSD in bytes, as CMD8 sends it.
#define MMC_EXT_CSD_SIZE 512U

// Card status bits, as carried by R1 and R1b responses (6.13). Most bits
// have the same place and meaning as on SD. Bit 7 is SWITCH_ERROR here and
// bit 3 is reserved, where SD has AKE_SEQ_ERROR. Bits marked "previous
// command" describe the command before the one that carries them.
#define MMC_R1_OUT_OF_RANGE       (1U << 31)
#define MMC_R1_ADDRESS_MISALIGN   (1U << 30)
#define MMC_R1_BLOCK_LEN_ERROR    (1U << 29)
#define MMC_R1_ERASE_SEQ_ERROR    (1U << 28)
#define MMC_R1_ERASE_PARAM        (1U << 27)
#define MMC_R1_WP_VIOLATION       (1U << 26)
#define MMC_R1_DEVICE_IS_LOCKED   (1U << 25)
#define MMC_R1_LOCK_UNLOCK_FAILED (1U << 24)
// Previous command: its CRC was wrong.
#define MMC_R1_COM_CRC_ERROR      (1U << 23)
// Previous command: it was not legal in the device's state.
#define MMC_R1_ILLEGAL_COMMAND    (1U << 22)
#define MMC_R1_DEVICE_ECC_FAILED  (1U << 21)
#define MMC_R1_CC_ERROR           (1U << 20)
#define MMC_R1_ERROR              (1U << 19)
#define MMC_R1_CID_CSD_OVERWRITE  (1U << 16)
#define MMC_R1_WP_ERASE_SKIP      (1U << 15)
#define MMC_R1_ERASE_RESET        (1U << 13)
// Bits 12:9 hold the device's state, see MMC_R1_CURRENT_STATE.
#define MMC_R1_READY_FOR_DATA     (1U << 8)
// The last CMD6 SWITCH could not be carried out. The device keeps the old
// value of the EXT_CSD byte.
#define MMC_R1_SWITCH_ERROR       (1U << 7)
// The device has an exception to report in EXT_CSD. Not an error.
#define MMC_R1_EXCEPTION_EVENT    (1U << 6)
#define MMC_R1_APP_CMD            (1U << 5)

/**
 * Card status bits that mean the command itself failed. The card layer passes
 * this in SDRequest_t.CardErrorMask for every R1 and R1b command to an MMC
 * device, and the host reports matching bits in SDResult_t.CardErrors.
 *
 * It holds the bits of SD_R1_ERROR_MASK, without bit 3 (reserved on MMC) and
 * with SWITCH_ERROR (bit 7). A CMD13 after a CMD6 therefore reports a refused
 * switch as a card error. COM_CRC_ERROR and ILLEGAL_COMMAND are left out for
 * the same reason as on SD: they describe the previous command, which got no
 * answer and has already been reported as a timeout. DEVICE_IS_LOCKED is a
 * state and EXCEPTION_EVENT a notice, so neither is an error.
 */
#define MMC_R1_ERROR_MASK (MMC_R1_OUT_OF_RANGE | MMC_R1_ADDRESS_MISALIGN | MMC_R1_BLOCK_LEN_ERROR | \
                           MMC_R1_ERASE_SEQ_ERROR | MMC_R1_ERASE_PARAM | MMC_R1_WP_VIOLATION |     \
                           MMC_R1_LOCK_UNLOCK_FAILED | MMC_R1_DEVICE_ECC_FAILED |                 \
                           MMC_R1_CC_ERROR | MMC_R1_ERROR | MMC_R1_CID_CSD_OVERWRITE |            \
                           MMC_R1_SWITCH_ERROR)

// The CURRENT_STATE field (bits 12:9) of a card status.
#define MMC_R1_CURRENT_STATE(status) (((status) >> 9) & 0xFU)

// Values of the CURRENT_STATE field. States 0 to 8 have the same numbers as
// on SD.
#define MMC_STATE_IDLE     0U
#define MMC_STATE_READY    1U
#define MMC_STATE_IDENT    2U
#define MMC_STATE_STANDBY  3U
#define MMC_STATE_TRANSFER 4U
#define MMC_STATE_DATA     5U
#define MMC_STATE_RECEIVE  6U
#define MMC_STATE_PROGRAM  7U
#define MMC_STATE_DISABLED 8U

// Operating conditions register (OCR), sent as the CMD1 argument and returned
// in its R3 response (7.1).
// Supply voltage window, bits 23:15. Each bit covers 0.1 V from 2.7 to 3.6 V,
// the same bits as on SD and in SDHostLimits_t.SupplyVoltages. Bit 7, the
// 1.70 to 1.95 V supply, is never offered.
#define MMC_OCR_VOLTAGE_MASK       0x00FF8000U
// Access mode, bits 30:29. In the argument, the sector mode value tells the
// device that the host can address sectors. In the response, it says how
// the device is addressed: in 512-byte sectors (devices above 2 GiB) or in
// bytes.
#define MMC_OCR_ACCESS_MODE_MASK   (3U << 29)
#define MMC_OCR_ACCESS_MODE_BYTE   (0U << 29)
#define MMC_OCR_ACCESS_MODE_SECTOR (2U << 29)
// Power up status. Clear while the device is still busy powering up, set
// once it is ready. The standard calls the bit "busy", but a set bit means
// not busy.
#define MMC_OCR_READY              (1U << 31)

// CMD6 (SWITCH) argument (6.10.4). Bits 25:24 hold the access mode, bits
// 23:16 the EXT_CSD byte index, bits 15:8 the value and bits 2:0 the command
// set. Write byte mode sets the byte to the value. Linux puts the normal
// command set (1) in bits 2:0, and so does this driver.
#define MMC_SWITCH_ACCESS_WRITE_BYTE 0x3U
#define MMC_SWITCH_COMMAND_SET       0x1U

// EXT_CSD bytes that setup changes with CMD6, and their values (7.4).
// CACHE_CTRL: bit 0 turns the volatile write cache on.
#define MMC_EXT_CSD_CACHE_CTRL        33U
#define MMC_CACHE_CTRL_ON             0x1U
// PARTITION_CONFIG: bits 2:0 (PARTITION_ACCESS) select the partition that
// data commands reach. Zero is the user area. The other bits configure
// booting and stay as they are.
#define MMC_EXT_CSD_PARTITION_CONFIG  179U
#define MMC_PARTITION_ACCESS_MASK     0x7U
// BUS_WIDTH: the number of data lines in bits 3:0. Values 0 to 2 move data
// on one clock edge (single data rate). Value 6 moves it on both clock edges
// (dual data rate) on eight lines, which HS400 needs. Bit 7 turns on
// enhanced strobe, so the device also sends its responses with the strobe
// signal. HS400 with enhanced strobe writes 0x86.
#define MMC_EXT_CSD_BUS_WIDTH         183U
#define MMC_BUS_WIDTH_1               0x0U
#define MMC_BUS_WIDTH_4               0x1U
#define MMC_BUS_WIDTH_8               0x2U
#define MMC_BUS_WIDTH_8_DDR           0x6U
#define MMC_BUS_WIDTH_STROBE          0x80U
// HS_TIMING: the bus timing in bits 3:0 and the driver strength of the
// device's outputs in bits 7:4. Driver strength 0 is the default 50 ohm
// type that every device must support. The driver writes 0 there, as Linux
// does when no board setting picks another type, so the HS200 value is 0x02
// and the HS400 value is 0x03.
#define MMC_EXT_CSD_HS_TIMING         185U
#define MMC_HS_TIMING_DEFAULT         0x0U
#define MMC_HS_TIMING_HIGH_SPEED      0x1U
#define MMC_HS_TIMING_HS200           0x2U
#define MMC_HS_TIMING_HS400           0x3U
#define MMC_HS_TIMING_DRIVER_SHIFT    4U
#define MMC_DRIVER_STRENGTH_DEFAULT   0x0U

/**
 * @brief Build the CMD6 argument that writes one EXT_CSD byte.
 *
 * @param index EXT_CSD byte index, 0 to 191 (the modes segment).
 * @param value Value to write.
 * @return The argument, in write byte mode with the normal command set.
 */
static inline uint32_t
MMCSwitchArgument(
    _In_ uint8_t index,
    _In_ uint8_t value)
{
    return (MMC_SWITCH_ACCESS_WRITE_BYTE << 24) | ((uint32_t)index << 16) | ((uint32_t)value << 8) |
           MMC_SWITCH_COMMAND_SET;
}

/**
 * @brief Build the argument of commands that name a device by its relative
 * address (CMD3, CMD7, CMD9 and CMD13). The address goes in bits 31:16 and
 * the lower bits are unused.
 */
static inline uint32_t
MMCRelativeAddressArgument(
    _In_ uint16_t relativeAddress)
{
    return (uint32_t)relativeAddress << 16;
}

/**
 * @brief Build the CMD1 argument.
 *
 * @param voltageWindow OCR voltage bits the host can supply. Bits outside
 *                      MMC_OCR_VOLTAGE_MASK are dropped.
 * @return The argument with the sector access mode, so a device above 2 GiB
 *         can report ready.
 */
static inline uint32_t
MMCOpCondArgument(
    _In_ uint32_t voltageWindow)
{
    return (voltageWindow & MMC_OCR_VOLTAGE_MASK) | MMC_OCR_ACCESS_MODE_SECTOR;
}

#endif //!__MMC_COMMANDS_H__
