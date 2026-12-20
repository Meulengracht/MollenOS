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
 * Registers of one Qualcomm GENI serial engine running I2C firmware. The
 * offsets and fields are the ones Linux uses (include/linux/soc/qcom/geni-se.h,
 * drivers/soc/qcom/qcom-geni-se.c and drivers/i2c/busses/i2c-qcom-geni.c,
 * checked on 2026-12-14). Every register is 32 bits wide and is only read and
 * written as 32 bits.
 *
 * Register block: 16 KiB per engine. The driver only uses offsets below
 * GENI_REGISTERS_END, and never touches the QUP wrapper or the clock
 * controller.
 */

#ifndef __GENI_REGISTERS_H__
#define __GENI_REGISTERS_H__

// Width of every register access in bytes.
#define GENI_REGISTER_SIZE 4U

// The driver uses no register at or above this offset, so the register range
// from the bus must be at least this long.
#define GENI_REGISTERS_END 0x1000U

// Identity registers, read once before the first transfer (I12).
// GENI_IF_DISABLE_RO: bit 0 set means firmware turned the FIFO interface off,
// so only GPI DMA can move data.
#define GENI_IF_DISABLE_RO  0x064U
// GENI_FW_REVISION_RO: bits 15 to 8 hold the protocol of the loaded engine
// firmware (3 is I2C), bits 7 to 0 the firmware version.
#define GENI_FW_REVISION_RO 0x068U
// SE_HW_PARAM_0 and _1: the transmit and the receive FIFO. Bits 29 to 24 give
// the width of a FIFO word in bits, bits 21 to 16 the depth in words.
// QUP hardware 3.10 and newer widens the depth field to bits 23 to 16. The
// driver does not read the QUP version, so it takes bits 21 to 16. That can
// only give a smaller depth than the engine has, never a larger one.
#define SE_HW_PARAM_0       0xE24U
#define SE_HW_PARAM_1       0xE28U

#define GENI_FW_PROTOCOL_SHIFT  8U
#define GENI_FW_PROTOCOL_MASK   0xFFU
#define GENI_FW_VERSION_MASK    0xFFU
#define GENI_PROTOCOL_I2C       3U
#define GENI_FIFO_IF_DISABLE    0x1U
#define GENI_FIFO_WIDTH_SHIFT   24U
#define GENI_FIFO_WIDTH_MASK    0x3FU
#define GENI_FIFO_DEPTH_SHIFT   16U
#define GENI_FIFO_DEPTH_MASK    0x3FU

// The engine's serial clock. GENI_SER_M_CLK_CFG holds the divider of the
// source clock in bits 15 to 4 and the enable in bit 0. SE_GENI_CLK_SEL
// selects the source clock level and is left as firmware set it.
#define GENI_SER_M_CLK_CFG  0x048U
#define SE_GENI_CLK_SEL     0x07CU
#define GENI_CLK_DIV_SHIFT  4U
#define GENI_CLK_DIV_MASK   0xFFFU
#define GENI_SER_CLK_EN     0x1U

// How bytes are packed into FIFO words, and the transfer mode.
#define SE_GENI_BYTE_GRAN       0x254U
#define SE_GENI_DMA_MODE_EN     0x258U
#define SE_GENI_TX_PACKING_CFG0 0x260U
#define SE_GENI_TX_PACKING_CFG1 0x264U
#define SE_GENI_RX_PACKING_CFG0 0x284U
#define SE_GENI_RX_PACKING_CFG1 0x288U
#define GENI_DMA_MODE_EN        0x1U

// Packing of four 8-bit bytes per 32-bit FIFO word, byte 0 in bits 7 to 0,
// each byte sent most significant bit first. Each of the four vectors is
// (start bit << 5) | (direction << 4) | ((length - 1) << 1) | stop:
// 0x0FE, 0x1FE, 0x2FE and 0x3FF (the last one with the stop bit). CFG0 holds
// vectors 0 and 1, CFG1 vectors 2 and 3, each pair as low | (high << 10).
// This is what Linux's geni_se_config_packing(se, 8, 4, true, ...) writes.
// BYTE_GRAN 0 means four 8-bit words per FIFO entry.
#define GENI_PACKING_CFG0 0x0007F8FEU
#define GENI_PACKING_CFG1 0x000FFEFEU
#define GENI_BYTE_GRAN_8  0x0U

// I2C transfer setup. TX_TRANS_LEN and RX_TRANS_LEN take the byte count of
// the next write or read. SCL_COUNTERS takes the SCL high count (bits 29 to
// 20), low count (bits 19 to 10) and cycle count (bits 9 to 0), in cycles of
// the divided serial clock.
#define SE_I2C_TX_TRANS_LEN  0x26CU
#define SE_I2C_RX_TRANS_LEN  0x270U
#define SE_I2C_SCL_COUNTERS  0x278U
#define GENI_SCL_HIGH_SHIFT  20U
#define GENI_SCL_LOW_SHIFT   10U
#define GENI_SCL_COUNT_MASK  0x3FFU

// The primary sequencer. M_CMD0 starts a command: the opcode in bits 31 to
// 27 and its parameters in bits 26 to 0. M_CMD_CTRL_REG cancels (bit 2) or
// aborts (bit 1) the running command.
#define SE_GENI_M_CMD0          0x600U
#define SE_GENI_M_CMD_CTRL_REG  0x604U
#define GENI_M_OPCODE_SHIFT     27U
#define GENI_M_PARAMS_MASK      0x07FFFFFFU
#define GENI_M_CMD_ABORT        0x2U
#define GENI_M_CMD_CANCEL       0x4U

// I2C opcodes and parameters of M_CMD0.
// STOP_STRETCH: end the command without a STOP condition, so the next
// command starts with a repeated START.
// The 7-bit target address sits in bits 15 to 9.
#define GENI_I2C_WRITE          0x1U
#define GENI_I2C_READ           0x2U
#define GENI_I2C_STOP_STRETCH   0x4U
#define GENI_I2C_ADDRESS_SHIFT  9U
#define GENI_I2C_ADDRESS_MASK   0x7FU

// Interrupt status of the primary sequencer. STATUS shows every event,
// EN selects which of them raise the engine's interrupt line, and a write
// of 1 to a bit of CLEAR clears that bit of STATUS.
#define SE_GENI_M_IRQ_STATUS    0x610U
#define SE_GENI_M_IRQ_EN        0x614U
#define SE_GENI_M_IRQ_CLEAR     0x618U
#define SE_GENI_S_IRQ_STATUS    0x640U
#define SE_GENI_S_IRQ_EN        0x644U
#define SE_GENI_S_IRQ_CLEAR     0x648U

// SE_GENI_M_IRQ_STATUS bits.
// CMD_DONE:      the command has ended, with or without an error.
// CMD_OVERRUN, ILLEGAL_CMD, CMD_FAILURE: the command failed.
// CMD_CANCEL:    a cancel has finished.
// CMD_ABORT:     an abort has finished.
// GP_IRQ_1:      NACK. SE_GENI_M_GP_LENGTH 0 means on the address.
// GP_IRQ_3:      a START or STOP where the protocol allows none.
// GP_IRQ_4:      arbitration lost, or the clock line could not be driven.
// RX_FIFO_WATERMARK: the receive FIFO holds at least the RX watermark.
// RX_FIFO_LAST:  the last byte of the read is in the receive FIFO.
// TX_FIFO_WATERMARK: the transmit FIFO holds at most the TX watermark.
#define GENI_M_CMD_DONE          (1U << 0)
#define GENI_M_CMD_OVERRUN       (1U << 1)
#define GENI_M_ILLEGAL_CMD       (1U << 2)
#define GENI_M_CMD_FAILURE       (1U << 3)
#define GENI_M_CMD_CANCEL_DONE   (1U << 4)
#define GENI_M_CMD_ABORT_DONE    (1U << 5)
#define GENI_M_GP_IRQ_0          (1U << 9)
#define GENI_M_GP_IRQ_1          (1U << 10)
#define GENI_M_GP_IRQ_2          (1U << 11)
#define GENI_M_GP_IRQ_3          (1U << 12)
#define GENI_M_GP_IRQ_4          (1U << 13)
#define GENI_M_GP_IRQ_5          (1U << 14)
#define GENI_M_RX_FIFO_WATERMARK (1U << 26)
#define GENI_M_RX_FIFO_LAST      (1U << 27)
#define GENI_M_TX_FIFO_WATERMARK (1U << 30)

// The events this driver turns on while a command runs, as Linux turns them
// on in FIFO mode (geni_se_init and geni_se_select_fifo_mode): the end of a
// command, its failure, overrun and illegal command, the end of a cancel or
// an abort, and the FIFO events. The general purpose events (GP_IRQ_0 to 5)
// are not turned on. Like Linux, the driver reads them from the status only
// when CMD_FAILURE is set, to tell why the command failed.
#define GENI_M_FAILURE_REASONS (GENI_M_CMD_OVERRUN | GENI_M_ILLEGAL_CMD | GENI_M_GP_IRQ_0 | GENI_M_GP_IRQ_1 | \
                                GENI_M_GP_IRQ_2 | GENI_M_GP_IRQ_3 | GENI_M_GP_IRQ_4 | GENI_M_GP_IRQ_5)
#define GENI_M_WATERMARKS (GENI_M_RX_FIFO_WATERMARK | GENI_M_TX_FIFO_WATERMARK)
#define GENI_M_EVENTS (GENI_M_CMD_DONE | GENI_M_CMD_OVERRUN | GENI_M_ILLEGAL_CMD | GENI_M_CMD_FAILURE | \
                       GENI_M_CMD_CANCEL_DONE | GENI_M_CMD_ABORT_DONE | GENI_M_RX_FIFO_WATERMARK | \
                       GENI_M_RX_FIFO_LAST | GENI_M_TX_FIFO_WATERMARK)

// The FIFOs. TX_FIFOn and RX_FIFOn are the FIFO ports (any offset inside
// them reaches the same FIFO, the driver uses the first). TX_FIFO_STATUS
// bits 27 to 0 give the number of words in the transmit FIFO, RX_FIFO_STATUS
// bits 24 to 0 those in the receive FIFO. The watermark registers take
// counts of words. A TX watermark of 0 turns the TX watermark event off.
// The watermark events are set again for as long as their FIFO level holds.
#define SE_GENI_TX_FIFOn             0x700U
#define SE_GENI_RX_FIFOn             0x780U
#define SE_GENI_TX_FIFO_STATUS       0x800U
#define SE_GENI_RX_FIFO_STATUS       0x804U
#define SE_GENI_TX_WATERMARK_REG     0x80CU
#define SE_GENI_RX_WATERMARK_REG     0x810U
#define SE_GENI_RX_RFR_WATERMARK_REG 0x814U
#define GENI_TX_FIFO_WORDS_MASK      0x0FFFFFFFU
#define GENI_RX_FIFO_WORDS_MASK      0x01FFFFFFU

// Bytes per FIFO word in the packing above.
#define GENI_BYTES_PER_WORD 4U

// SE_GENI_M_GP_LENGTH: bytes the last command moved on the bus. Read after
// a NACK to tell the address from the data.
#define SE_GENI_M_GP_LENGTH 0x910U

// Engine interrupt routing and the DMA side, which this driver keeps off.
// SE_IRQ_EN bit 2 lets the primary sequencer raise the engine's line. Bits
// 0, 1 and 3 are DMA receive, DMA transmit and the secondary sequencer.
#define SE_DMA_TX_IRQ_CLR  0xC44U
#define SE_DMA_RX_IRQ_CLR  0xD44U
#define SE_GSI_EVENT_EN    0xE18U
#define SE_IRQ_EN          0xE1CU
#define GENI_SE_M_IRQ_EN   0x4U

#endif //!__GENI_REGISTERS_H__
