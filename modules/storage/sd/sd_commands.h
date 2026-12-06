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
 * SD memory card commands and the fields of their arguments and responses.
 * Names in the comments are those of the SD Physical Layer Simplified
 * Specification, so a reader can look each one up. Section numbers in
 * parentheses refer to that document.
 *
 * Only SD values live here. MMC and eMMC reuse some opcodes with another
 * meaning (opcode 8 is SEND_IF_COND on SD and SEND_EXT_CSD on MMC), so every
 * name carries the SD_ prefix and the SD command name. MMC values get their
 * own header.
 */

#ifndef __SD_COMMANDS_H__
#define __SD_COMMANDS_H__

#include <os/osdefs.h>

// Command opcodes. An "ACMD" is an application command. The card accepts it
// only as the command right after CMD55 (APP_CMD), and the same opcode without
// CMD55 in front is a different command or an illegal one.
// CMD0 GO_IDLE_STATE: reset the card to the idle state. No response.
#define SD_CMD_GO_IDLE_STATE        0U
// CMD2 ALL_SEND_CID: the card sends its identification register (CID). R2.
#define SD_CMD_ALL_SEND_CID         2U
// CMD3 SEND_RELATIVE_ADDR: the card picks and publishes its relative address. R6.
#define SD_CMD_SEND_RELATIVE_ADDR   3U
// CMD11 VOLTAGE_SWITCH: the card switches its lines from 3.3 V to 1.8 V
// signaling. Only valid right after an ACMD41 answer with S18A set. R1.
#define SD_CMD_VOLTAGE_SWITCH       11U
// CMD6 SWITCH_FUNC: check or switch a card function, such as high speed, and
// send the 64-byte switch status as a data read. R1.
#define SD_CMD_SWITCH_FUNC          6U
// CMD7 SELECT/DESELECT_CARD: select the card with this relative address. R1b.
#define SD_CMD_SELECT_CARD          7U
// CMD8 SEND_IF_COND: check the supply voltage and the card's interface version. R7.
#define SD_CMD_SEND_IF_COND         8U
// CMD9 SEND_CSD: the card sends its card specific data register (CSD). R2.
#define SD_CMD_SEND_CSD             9U
// CMD13 SEND_STATUS: the card sends its card status. R1.
#define SD_CMD_SEND_STATUS          13U
// CMD16 SET_BLOCKLEN: set the block length of byte addressed cards. R1.
#define SD_CMD_SET_BLOCKLEN         16U
// Data commands (4.3.3 and 4.3.4). The argument is the data address of the
// first block: a sector number on high capacity cards, a byte offset on
// standard capacity cards. All four answer R1.
// CMD17 READ_SINGLE_BLOCK: read one block.
#define SD_CMD_READ_SINGLE_BLOCK    17U
// CMD18 READ_MULTIPLE_BLOCK: read blocks until the card gets CMD12.
#define SD_CMD_READ_MULTIPLE_BLOCK  18U
// CMD19 SEND_TUNING_BLOCK: the card sends a fixed bit pattern on the data
// lines, so the host can find its sampling point at an SD UHS timing. R1.
// The card layer sends it as a tuning request (SDDataTuning in host.h), and
// the host repeats it as often as it needs.
#define SD_CMD_SEND_TUNING_BLOCK    19U
// CMD24 WRITE_BLOCK: write one block.
#define SD_CMD_WRITE_BLOCK          24U
// CMD25 WRITE_MULTIPLE_BLOCK: write blocks until the card gets CMD12.
#define SD_CMD_WRITE_MULTIPLE_BLOCK 25U
// CMD55 APP_CMD: the next command is an application command. R1.
#define SD_CMD_APP_CMD              55U
// ACMD6 SET_BUS_WIDTH: set the number of data lines the card uses. R1.
#define SD_ACMD_SET_BUS_WIDTH       6U
// ACMD13 SD_STATUS: the card sends its 64-byte SD status as a data read. R1.
#define SD_ACMD_SD_STATUS           13U
// ACMD41 SD_SEND_OP_COND: start card power up and report the OCR. R3.
#define SD_ACMD_SD_SEND_OP_COND     41U
// ACMD51 SEND_SCR: the card sends its 8-byte SD configuration register (SCR). R1.
#define SD_ACMD_SEND_SCR            51U

// Size of one sector in bytes. Block addressed cards always use it, and setup
// sets byte addressed cards to it with CMD16.
#define SD_SECTOR_SIZE 512U

// Size of the SCR in bytes, as ACMD51 sends it.
#define SD_SCR_SIZE 8U

// Size of the SD Status register (SSR) in bytes, as ACMD13 sends it.
#define SD_SSR_SIZE 64U

// Size of the switch status in bytes, as CMD6 sends it.
#define SD_SWITCH_STATUS_SIZE 64U

// Size of the CMD19 tuning block in bytes. SD UHS timings run on four data
// lines, where the block is 64 bytes (tuning_blk_pattern_4bit in Linux).
#define SD_TUNING_BLOCK_SIZE 64U

// Card status bits, as carried by R1 and R1b responses (SD 4.10.1). Bits
// marked "previous command" describe the command before the one that carries
// them: the card did not answer that command at all, and reports why in the
// next response.
#define SD_R1_OUT_OF_RANGE       (1U << 31)
#define SD_R1_ADDRESS_ERROR      (1U << 30)
#define SD_R1_BLOCK_LEN_ERROR    (1U << 29)
#define SD_R1_ERASE_SEQ_ERROR    (1U << 28)
#define SD_R1_ERASE_PARAM        (1U << 27)
#define SD_R1_WP_VIOLATION       (1U << 26)
#define SD_R1_CARD_IS_LOCKED     (1U << 25)
#define SD_R1_LOCK_UNLOCK_FAILED (1U << 24)
// Previous command: its CRC was wrong.
#define SD_R1_COM_CRC_ERROR      (1U << 23)
// Previous command: it was not legal in the card's state.
#define SD_R1_ILLEGAL_COMMAND    (1U << 22)
#define SD_R1_CARD_ECC_FAILED    (1U << 21)
#define SD_R1_CC_ERROR           (1U << 20)
#define SD_R1_ERROR              (1U << 19)
#define SD_R1_CSD_OVERWRITE      (1U << 16)
#define SD_R1_WP_ERASE_SKIP      (1U << 15)
#define SD_R1_CARD_ECC_DISABLED  (1U << 14)
#define SD_R1_ERASE_RESET        (1U << 13)
// Bits 12:9 hold the card's state, see SD_R1_CURRENT_STATE.
#define SD_R1_READY_FOR_DATA     (1U << 8)
// The card took the command as an application command.
#define SD_R1_APP_CMD            (1U << 5)
#define SD_R1_AKE_SEQ_ERROR      (1U << 3)

/**
 * Card status bits that mean the command itself failed. The card layer passes
 * this in SDRequest_t.CardErrorMask for every R1 and R1b command, and the host
 * reports matching bits in SDResult_t.CardErrors.
 *
 * COM_CRC_ERROR and ILLEGAL_COMMAND are left out on purpose. They describe the
 * previous command, which got no response, and the host has already reported
 * that as a timeout. They also show up during normal setup: a legacy card does
 * not know CMD8, so the CMD55 after it carries ILLEGAL_COMMAND. CARD_IS_LOCKED
 * is a state, and the status bits below bit 16 are not errors.
 */
#define SD_R1_ERROR_MASK (SD_R1_OUT_OF_RANGE | SD_R1_ADDRESS_ERROR | SD_R1_BLOCK_LEN_ERROR | \
                          SD_R1_ERASE_SEQ_ERROR | SD_R1_ERASE_PARAM | SD_R1_WP_VIOLATION |   \
                          SD_R1_LOCK_UNLOCK_FAILED | SD_R1_CARD_ECC_FAILED |                 \
                          SD_R1_CC_ERROR | SD_R1_ERROR | SD_R1_CSD_OVERWRITE |               \
                          SD_R1_AKE_SEQ_ERROR)

// The CURRENT_STATE field (bits 12:9) of a card status.
#define SD_R1_CURRENT_STATE(status) (((status) >> 9) & 0xFU)

// Values of the CURRENT_STATE field. The card reports the state it was in
// when it received the command.
#define SD_STATE_IDLE     0U
#define SD_STATE_READY    1U
#define SD_STATE_IDENT    2U
#define SD_STATE_STANDBY  3U
#define SD_STATE_TRANSFER 4U
#define SD_STATE_DATA     5U
#define SD_STATE_RECEIVE  6U
#define SD_STATE_PROGRAM  7U
#define SD_STATE_DISABLED 8U

// Operating conditions register (OCR), sent as the ACMD41 argument and
// returned in its R3 response (SD 5.1).
// Supply voltage window, bits 23:15. Each bit covers 0.1 V from 2.7 to 3.6 V,
// and SDHostLimits_t.SupplyVoltages uses the same bits.
#define SD_OCR_VOLTAGE_MASK 0x00FF8000U
// S18R in the argument asks whether the card can switch its lines to 1.8 V
// signaling. Set only when setup may use an SD UHS timing (sd_setup.c).
#define SD_OCR_S18R         (1U << 24)
// S18A in the response: the card accepts the switch to 1.8 V, and setup
// must send CMD11 next if it wants it. Valid once SD_OCR_READY is set.
#define SD_OCR_S18A         (1U << 24)
// HCS in the argument tells the card that the host supports high capacity
// cards. Set only after a good CMD8 answer.
#define SD_OCR_HCS          (1U << 30)
// CCS in the response is valid once SD_OCR_READY is set. Set means a high
// capacity card (SDHC or SDXC), which is addressed in 512-byte sectors.
// Clear means a standard capacity card (SDSC), which is addressed in bytes.
#define SD_OCR_CCS          (1U << 30)
// Card power up status. Clear while the card is still busy powering up, set
// once it is ready. The specification calls the bit "busy", but a set bit
// means not busy.
#define SD_OCR_READY        (1U << 31)

// CMD8 (SEND_IF_COND) argument and R7 response (SD 4.3.13). Bits 11:8 hold the
// supply voltage, bits 7:0 a check pattern. A card that supports the voltage
// answers with both fields unchanged.
// Voltage field value for 2.7 to 3.6 V, the only defined range.
#define SD_IF_COND_VOLTAGE_27_36 0x1U
// Check pattern. 0xAA is the value the specification recommends.
#define SD_IF_COND_CHECK_PATTERN 0xAAU
// Bits of the response that must repeat the argument.
#define SD_IF_COND_ECHO_MASK     0xFFFU

// R6 response of CMD3 (SD 4.9.5). Bits 31:16 hold the new relative card
// address. Bits 15:0 hold a short card status: bit 15 is COM_CRC_ERROR, bit 14
// ILLEGAL_COMMAND (both about the previous command), bit 13 ERROR and bits
// 12:0 the same as in R1.
#define SD_R6_ERROR (1U << 13)

// ACMD6 (SET_BUS_WIDTH) argument (SD 4.3.11). Bits 1:0 select the number of
// data lines, and the other bits must be zero.
#define SD_BUS_WIDTH_ARGUMENT_1 0x0U
#define SD_BUS_WIDTH_ARGUMENT_4 0x2U

// CMD6 (SWITCH_FUNC) argument (SD 4.3.10). The card groups its optional
// features in six function groups. Group 1 is the access mode, where function
// 0 is default speed and function 1 is high speed. Bits 23:0 hold one 4-bit
// field per group, group 1 in bits 3:0 and group 6 in bits 23:20. The value
// 0xF in a field keeps that group as it is. Bits 30:24 must be zero.
// Bit 31 clear asks only whether a switch would work (check mode). Bit 31 set
// makes the switch (switch mode). The card answers both with the switch status.
#define SD_SWITCH_MODE_CHECK    0x00000000U
#define SD_SWITCH_MODE_SWITCH   0x80000000U
#define SD_SWITCH_KEEP_ALL      0x00FFFFFFU
#define SD_SWITCH_GROUP_1_MASK  0x0000000FU

/**
 * @brief Build the CMD6 argument that selects a function of group 1 and keeps
 * every other group as it is.
 *
 * @param mode SD_SWITCH_MODE_CHECK or SD_SWITCH_MODE_SWITCH.
 * @param function Function of group 1, 0 to 14. 15 means "keep".
 * @return The argument.
 */
static inline uint32_t
SDSwitchGroup1Argument(
    _In_ uint32_t mode,
    _In_ uint32_t function)
{
    return mode | (SD_SWITCH_KEEP_ALL & ~SD_SWITCH_GROUP_1_MASK) | (function & SD_SWITCH_GROUP_1_MASK);
}

/**
 * @brief Extract the relative card address from a CMD3 (R6) response.
 */
static inline uint16_t
SDR6RelativeAddress(
    _In_ uint32_t response)
{
    return (uint16_t)(response >> 16);
}

/**
 * @brief Build the argument of commands that name a card by its relative
 * address (CMD7, CMD9, CMD13 and CMD55). The address goes in bits 31:16 and
 * the lower bits are unused.
 */
static inline uint32_t
SDRelativeAddressArgument(
    _In_ uint16_t relativeAddress)
{
    return (uint32_t)relativeAddress << 16;
}

/**
 * @brief Build the CMD8 argument from a voltage field value and a check pattern.
 */
static inline uint32_t
SDIfCondArgument(
    _In_ uint32_t voltage,
    _In_ uint32_t checkPattern)
{
    return ((voltage & 0xFU) << 8) | (checkPattern & 0xFFU);
}

/**
 * @brief Build the ACMD41 argument.
 *
 * @param voltageWindow OCR voltage bits the host can supply. Bits outside
 *                      SD_OCR_VOLTAGE_MASK are dropped.
 * @param highCapacity Set HCS. Only allowed after a good CMD8 answer.
 * @param lowVoltage Set S18R, which asks for the switch to 1.8 V signaling.
 * @return The argument. XPC and every other bit stay clear.
 */
static inline uint32_t
SDOpCondArgument(
    _In_ uint32_t voltageWindow,
    _In_ bool     highCapacity,
    _In_ bool     lowVoltage)
{
    uint32_t argument = voltageWindow & SD_OCR_VOLTAGE_MASK;

    if (highCapacity) {
        argument |= SD_OCR_HCS;
    }
    if (lowVoltage) {
        argument |= SD_OCR_S18R;
    }
    return argument;
}

#endif //!__SD_COMMANDS_H__
