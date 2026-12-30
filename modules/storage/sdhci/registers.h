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
 * Standard SDHCI host register map, taken from the SD Host Controller
 * Simplified Specification. Only the parts this driver uses are defined:
 * the version 2 and 3 programming model with ADMA2, the 1.8 V signaling
 * enable, the bus speed modes and sampling clock tuning that SD UHS-I and
 * MMC HS200 need, and the bus speed mode of MMC HS400, which is outside the
 * specification. Command queueing and the
 * version 4 additions are left out, except for the bits that reset handling
 * must clear.
 *
 * Offsets are in bytes from the start of the slot's register window. Every
 * register has a fixed width, given in brackets after its name. The width is
 * part of the access contract. A standard host accepts 8, 16 and 32-bit
 * accesses at the natural offset. BCM2711 accepts only 32-bit accesses, so its
 * variant reads the aligned 32-bit word that holds a smaller register and
 * shifts by (offset & 3) * 8 bits. It also writes some registers in pairs, see
 * SDHCI_BLOCK_SIZE_COUNT and SDHCI_TRANSFER_MODE_COMMAND.
 *
 * W1C marks write-one-to-clear bits. Writing 1 clears the bit and writing 0
 * leaves it alone. Acknowledge them by writing the exact mask of bits to clear.
 * A read-modify-write would also clear bits that were set after the read.
 */

#ifndef __SDHCI_REGISTERS_H__
#define __SDHCI_REGISTERS_H__

// SDMA system address, or the CMD23 block count when Auto CMD23 is used [32].
// This driver uses neither, the register is defined so reset code can name it.
#define SDHCI_SDMA_ADDRESS 0x00U
#define SDHCI_ARGUMENT2    0x00U

// Block size [16]. Bits 11:0 hold the bytes per block (1 to 2048). Bits 14:12
// select the SDMA buffer boundary and are unused with ADMA2, so keep them zero.
#define SDHCI_BLOCK_SIZE             0x04U
#define SDHCI_BLOCK_SIZE_MASK        0x0FFFU
#define SDHCI_BLOCK_SIZE_SDMA_SHIFT  12U
#define SDHCI_BLOCK_SIZE_SDMA_MASK   (0x7U << SDHCI_BLOCK_SIZE_SDMA_SHIFT)
#define SDHCI_BLOCK_SIZE_MAXIMUM     2048U

// Block count [16]. Number of blocks in a multiple-block transfer. The host
// counts it down while the transfer runs, so it only has a meaning while the
// block count enable bit in the transfer mode register is set.
#define SDHCI_BLOCK_COUNT         0x06U
#define SDHCI_BLOCK_COUNT_MAXIMUM 0xFFFFU

// Block size and block count as one 32-bit word [32]. Block size is in bits
// 15:0 and block count in bits 31:16. BCM2711 needs this combined write.
#define SDHCI_BLOCK_SIZE_COUNT       0x04U
#define SDHCI_BLOCK_COUNT_WORD_SHIFT 16U

// Command argument [32]. Bits 39:8 of the command sent to the card.
#define SDHCI_ARGUMENT 0x08U

// Transfer mode [16]. Describes the data phase of the next command. Write it
// before the command register, because the command write starts the operation.
#define SDHCI_TRANSFER_MODE              0x0CU
#define SDHCI_TRANSFER_DMA               (1U << 0)
#define SDHCI_TRANSFER_BLOCK_COUNT       (1U << 1)
#define SDHCI_TRANSFER_AUTO_CMD_SHIFT    2U
#define SDHCI_TRANSFER_AUTO_CMD_MASK     (0x3U << SDHCI_TRANSFER_AUTO_CMD_SHIFT)
#define SDHCI_TRANSFER_AUTO_CMD12        (0x1U << SDHCI_TRANSFER_AUTO_CMD_SHIFT)
#define SDHCI_TRANSFER_AUTO_CMD23        (0x2U << SDHCI_TRANSFER_AUTO_CMD_SHIFT)
// Set for card to host transfers (reads). Clear for writes.
#define SDHCI_TRANSFER_READ              (1U << 4)
#define SDHCI_TRANSFER_MULTIPLE_BLOCKS   (1U << 5)

// Command [16]. Writing the upper byte starts the command, so it is the last
// write of every submission. Bits 13:8 hold the command index (opcode).
#define SDHCI_COMMAND                    0x0EU
#define SDHCI_COMMAND_RESPONSE_MASK      0x0003U
#define SDHCI_COMMAND_RESPONSE_NONE      0x0000U
#define SDHCI_COMMAND_RESPONSE_136       0x0001U
#define SDHCI_COMMAND_RESPONSE_48        0x0002U
#define SDHCI_COMMAND_RESPONSE_48_BUSY   0x0003U
// Have the host check the response CRC and that the response carries the same
// command index. R2 and R3 have no index field and R3 has no CRC either.
#define SDHCI_COMMAND_CRC_CHECK          (1U << 3)
#define SDHCI_COMMAND_INDEX_CHECK        (1U << 4)
#define SDHCI_COMMAND_DATA_PRESENT       (1U << 5)
#define SDHCI_COMMAND_TYPE_SHIFT         6U
#define SDHCI_COMMAND_TYPE_MASK          (0x3U << SDHCI_COMMAND_TYPE_SHIFT)
#define SDHCI_COMMAND_TYPE_NORMAL        (0x0U << SDHCI_COMMAND_TYPE_SHIFT)
// Used for CMD12 and CMD52 abort, so the host resets its data state afterwards.
#define SDHCI_COMMAND_TYPE_ABORT         (0x3U << SDHCI_COMMAND_TYPE_SHIFT)
#define SDHCI_COMMAND_INDEX_SHIFT        8U
#define SDHCI_COMMAND_INDEX_MASK         (0x3FU << SDHCI_COMMAND_INDEX_SHIFT)

// Transfer mode and command as one 32-bit word [32]. Transfer mode is in bits
// 15:0 and command in bits 31:16. BCM2711 needs this combined write.
#define SDHCI_TRANSFER_MODE_COMMAND 0x0CU
#define SDHCI_COMMAND_WORD_SHIFT    16U

// Response words [32 each, four registers]. A 48-bit response puts card bits
// 39:8 into SDHCI_RESPONSE(0). A 136-bit response leaves out the CRC7 and end
// bit, so card bits 127:8 sit in bits 119:0 of the four words. An Auto CMD12
// response lands in SDHCI_RESPONSE(3).
#define SDHCI_RESPONSE_BASE        0x10U
#define SDHCI_RESPONSE(index)      (SDHCI_RESPONSE_BASE + ((index) * 4U))
#define SDHCI_RESPONSE_COUNT       4U
#define SDHCI_RESPONSE_AUTO_CMD    3U

// Buffer data port [32] at 0x20 is used only for PIO, which this driver does
// not implement. It is intentionally not defined.

// Present state [32]. Read only.
#define SDHCI_PRESENT_STATE              0x24U
// The CMD line is in use. No new command may be written.
#define SDHCI_PRESENT_COMMAND_INHIBIT    (1U << 0)
// The DAT lines are in use, either by data or by card busy after an R1b reply.
#define SDHCI_PRESENT_DATA_INHIBIT       (1U << 1)
#define SDHCI_PRESENT_DATA_ACTIVE        (1U << 2)
#define SDHCI_PRESENT_WRITE_ACTIVE       (1U << 8)
#define SDHCI_PRESENT_READ_ACTIVE        (1U << 9)
#define SDHCI_PRESENT_CARD_INSERTED      (1U << 16)
#define SDHCI_PRESENT_CARD_STABLE        (1U << 17)
#define SDHCI_PRESENT_CARD_DETECT_LEVEL  (1U << 18)
// Level of the write protect pin. Set means writes are allowed.
#define SDHCI_PRESENT_WRITE_ENABLED      (1U << 19)
// Levels of the data lines DAT0 to DAT3, one bit per line. A set bit means
// the line reads high. Linux names the field SDHCI_DATA_LVL_MASK.
#define SDHCI_PRESENT_DAT_LEVEL_SHIFT    20U
#define SDHCI_PRESENT_DAT_LEVEL_MASK     (0xFU << SDHCI_PRESENT_DAT_LEVEL_SHIFT)
// DAT0 held low by the card means it is still busy.
#define SDHCI_PRESENT_DAT0_LEVEL         (1U << 20)
#define SDHCI_PRESENT_DAT1_LEVEL         (1U << 21)
#define SDHCI_PRESENT_DAT2_LEVEL         (1U << 22)
#define SDHCI_PRESENT_DAT3_LEVEL         (1U << 23)
#define SDHCI_PRESENT_CMD_LEVEL          (1U << 24)

// Host control 1 [8].
#define SDHCI_HOST_CONTROL1              0x28U
#define SDHCI_HOST_CONTROL1_LED          (1U << 0)
#define SDHCI_HOST_CONTROL1_4BIT         (1U << 1)
#define SDHCI_HOST_CONTROL1_HIGH_SPEED   (1U << 2)
#define SDHCI_HOST_CONTROL1_DMA_SHIFT    3U
#define SDHCI_HOST_CONTROL1_DMA_MASK     (0x3U << SDHCI_HOST_CONTROL1_DMA_SHIFT)
#define SDHCI_HOST_CONTROL1_DMA_SDMA     (0x0U << SDHCI_HOST_CONTROL1_DMA_SHIFT)
#define SDHCI_HOST_CONTROL1_DMA_ADMA2_32 (0x2U << SDHCI_HOST_CONTROL1_DMA_SHIFT)
#define SDHCI_HOST_CONTROL1_DMA_ADMA2_64 (0x3U << SDHCI_HOST_CONTROL1_DMA_SHIFT)
// Eight data lines. Takes precedence over the 4-bit bit when set.
#define SDHCI_HOST_CONTROL1_8BIT         (1U << 5)
#define SDHCI_HOST_CONTROL1_CD_TEST_LEVEL  (1U << 6)
#define SDHCI_HOST_CONTROL1_CD_TEST_ENABLE (1U << 7)

// Power control [8]. Select the voltage first, then set bus power in a second
// write. A full reset clears this register.
#define SDHCI_POWER_CONTROL            0x29U
#define SDHCI_POWER_BUS_ON             (1U << 0)
#define SDHCI_POWER_VOLTAGE_SHIFT      1U
#define SDHCI_POWER_VOLTAGE_MASK       (0x7U << SDHCI_POWER_VOLTAGE_SHIFT)
#define SDHCI_POWER_VOLTAGE_330        (0x7U << SDHCI_POWER_VOLTAGE_SHIFT)
#define SDHCI_POWER_VOLTAGE_300        (0x6U << SDHCI_POWER_VOLTAGE_SHIFT)
#define SDHCI_POWER_VOLTAGE_180        (0x5U << SDHCI_POWER_VOLTAGE_SHIFT)

// Block gap control [8]. Stop and continue at block gaps. Unused, kept zero.
#define SDHCI_BLOCK_GAP_CONTROL        0x2AU
#define SDHCI_BLOCK_GAP_STOP           (1U << 0)
#define SDHCI_BLOCK_GAP_CONTINUE       (1U << 1)

// Wakeup control [8]. Wake events while the host is suspended. Unused, kept zero.
#define SDHCI_WAKEUP_CONTROL           0x2BU
#define SDHCI_WAKEUP_CARD_INTERRUPT    (1U << 0)
#define SDHCI_WAKEUP_CARD_INSERTION    (1U << 1)
#define SDHCI_WAKEUP_CARD_REMOVAL      (1U << 2)

// Clock control [16]. The card clock is the base clock divided by a 10-bit
// divider N: N = 0 gives the base clock itself, otherwise base / (2 * N).
// Bits 15:8 hold N bits 7:0 and bits 7:6 hold N bits 9:8. Version 2 hosts
// only have the 8-bit field and accept powers of two only.
// Order of use: enable the internal clock, wait for stable, then enable the
// card clock. Clear the card clock enable before changing the divider.
#define SDHCI_CLOCK_CONTROL            0x2CU
#define SDHCI_CLOCK_INTERNAL_ENABLE    (1U << 0)
#define SDHCI_CLOCK_INTERNAL_STABLE    (1U << 1)
#define SDHCI_CLOCK_CARD_ENABLE        (1U << 2)
#define SDHCI_CLOCK_PROGRAMMABLE       (1U << 5)
#define SDHCI_CLOCK_DIVIDER_HIGH_SHIFT 6U
#define SDHCI_CLOCK_DIVIDER_HIGH_MASK  (0x3U << SDHCI_CLOCK_DIVIDER_HIGH_SHIFT)
#define SDHCI_CLOCK_DIVIDER_SHIFT      8U
#define SDHCI_CLOCK_DIVIDER_MASK       (0xFFU << SDHCI_CLOCK_DIVIDER_SHIFT)
#define SDHCI_CLOCK_DIVIDER_MAXIMUM_V2 256U
#define SDHCI_CLOCK_DIVIDER_MAXIMUM_V3 2046U

// Timeout control [8]. The data timeout is the timeout clock times
// 2^(13 + value). 0xE is the longest, 0xF is reserved.
#define SDHCI_TIMEOUT_CONTROL          0x2EU
#define SDHCI_TIMEOUT_VALUE_MASK       0x0FU
#define SDHCI_TIMEOUT_VALUE_MAXIMUM    0x0EU

// Software reset [8]. Each bit stays set until the reset is done, so poll for
// it to clear with a deadline. A full reset also clears power control, host
// control, clock control and the interrupt enables.
#define SDHCI_SOFTWARE_RESET           0x2FU
#define SDHCI_RESET_ALL                (1U << 0)
#define SDHCI_RESET_COMMAND            (1U << 1)
#define SDHCI_RESET_DATA               (1U << 2)

// Interrupt status [16 + 16, W1C], status enable [16 + 16] and signal enable
// [16 + 16]. Each is a pair of 16-bit registers: normal status at the lower
// offset and error status 2 bytes higher. All three pairs are also full 32-bit
// registers at 0x30, 0x34 and 0x38, with normal bits in 15:0 and error bits in
// 31:16. The fast interrupt handler uses only the 32-bit form, which every
// variant supports. The masks below use that 32-bit layout.
//
// Status enable decides whether an event is latched in the status register at
// all. Signal enable decides whether a latched event raises the interrupt line.
#define SDHCI_INTERRUPT_STATUS         0x30U
#define SDHCI_NORMAL_INTERRUPT_STATUS  0x30U
#define SDHCI_ERROR_INTERRUPT_STATUS   0x32U
#define SDHCI_INTERRUPT_ENABLE         0x34U
#define SDHCI_NORMAL_INTERRUPT_ENABLE  0x34U
#define SDHCI_ERROR_INTERRUPT_ENABLE   0x36U
#define SDHCI_INTERRUPT_SIGNAL         0x38U
#define SDHCI_NORMAL_INTERRUPT_SIGNAL  0x38U
#define SDHCI_ERROR_INTERRUPT_SIGNAL   0x3AU

// Normal interrupt bits, 32-bit layout bits 15:0.
#define SDHCI_INT_COMMAND_COMPLETE     (1U << 0)
// Data phase done, or card busy released after an R1b response.
#define SDHCI_INT_TRANSFER_COMPLETE    (1U << 1)
#define SDHCI_INT_BLOCK_GAP            (1U << 2)
// SDMA boundary, or an ADMA2 descriptor with its interrupt attribute.
#define SDHCI_INT_DMA                  (1U << 3)
#define SDHCI_INT_BUFFER_WRITE_READY   (1U << 4)
#define SDHCI_INT_BUFFER_READ_READY    (1U << 5)
#define SDHCI_INT_CARD_INSERTION       (1U << 6)
#define SDHCI_INT_CARD_REMOVAL         (1U << 7)
// Interrupt from an SDIO card. Not W1C, it follows the card's line.
#define SDHCI_INT_CARD_INTERRUPT       (1U << 8)
// Re-tuning event: the host wants its sampling point tuned again. Only a
// host in re-tuning mode 2 or 3 raises it (SDHCI_CAPS1_RETUNING_MODE_MASK).
// Linux calls it SDHCI_INT_RETUNE and never writes it back to clear it.
#define SDHCI_INT_RETUNING             (1U << 12)
// Set while any error bit is set. Read only, clear the error bits instead.
#define SDHCI_INT_ERROR_SUMMARY        (1U << 15)
#define SDHCI_INT_NORMAL_MASK          0x0000FFFFU

// Error interrupt bits, 32-bit layout bits 31:16.
#define SDHCI_INT_COMMAND_TIMEOUT      (1U << 16)
#define SDHCI_INT_COMMAND_CRC          (1U << 17)
#define SDHCI_INT_COMMAND_END_BIT      (1U << 18)
#define SDHCI_INT_COMMAND_INDEX        (1U << 19)
#define SDHCI_INT_DATA_TIMEOUT         (1U << 20)
#define SDHCI_INT_DATA_CRC             (1U << 21)
#define SDHCI_INT_DATA_END_BIT         (1U << 22)
#define SDHCI_INT_CURRENT_LIMIT        (1U << 23)
// Details are in SDHCI_AUTO_CMD_STATUS.
#define SDHCI_INT_AUTO_CMD             (1U << 24)
// Details are in SDHCI_ADMA_ERROR_STATUS and SDHCI_ADMA_ADDRESS.
#define SDHCI_INT_ADMA                 (1U << 25)
#define SDHCI_INT_TUNING               (1U << 26)
#define SDHCI_INT_ERROR_MASK           0xFFFF0000U

#define SDHCI_INT_COMMAND_ERRORS (SDHCI_INT_COMMAND_TIMEOUT | SDHCI_INT_COMMAND_CRC | \
                                  SDHCI_INT_COMMAND_END_BIT | SDHCI_INT_COMMAND_INDEX)
#define SDHCI_INT_DATA_ERRORS    (SDHCI_INT_DATA_TIMEOUT | SDHCI_INT_DATA_CRC | \
                                  SDHCI_INT_DATA_END_BIT | SDHCI_INT_ADMA | SDHCI_INT_AUTO_CMD)

// Auto CMD error status [16]. Read only. Valid when SDHCI_INT_AUTO_CMD is set.
#define SDHCI_AUTO_CMD_STATUS          0x3CU
#define SDHCI_AUTO_CMD12_NOT_EXECUTED  (1U << 0)
#define SDHCI_AUTO_CMD_TIMEOUT         (1U << 1)
#define SDHCI_AUTO_CMD_CRC             (1U << 2)
#define SDHCI_AUTO_CMD_END_BIT         (1U << 3)
#define SDHCI_AUTO_CMD_INDEX           (1U << 4)
// The command written after the Auto CMD12 failure was not sent.
#define SDHCI_AUTO_CMD_COMMAND_NOT_ISSUED (1U << 7)

// Host control 2 [16]. Version 3 and later. This driver sets the 1.8 V
// signaling enable bit, the bus speed mode (UHS field) for the timing, and
// the two tuning bits while it tunes. The preset value and driver strength
// fields stay zero. Reset handling clears the version 4 fields so a newer
// host runs the version 2/3 programming model.
#define SDHCI_HOST_CONTROL2              0x3EU
// Bus speed mode, used only while the lines signal at 1.8 V. Default and
// high speed timing use SDR12 (zero). Each SD UHS timing uses its own mode.
// MMC HS200 uses SDR104, the mode for up to 208 MHz with tuning. MMC HS400
// uses 5, a value the SD Host Controller specification leaves reserved. It
// is not a standard mode, but Linux writes it on every SDHCI host at HS400
// (SDHCI_CTRL_HS400 in sdhci_set_uhs_signaling, marked "Non-standard"
// there), and hosts that run HS400 take it. The values follow
// sdhci_set_uhs_signaling and SDHCI_CTRL_UHS_* in Linux's sdhci.h.
#define SDHCI_HOST_CONTROL2_UHS_MASK     0x0007U
#define SDHCI_HOST_CONTROL2_UHS_SDR12    0x0000U
#define SDHCI_HOST_CONTROL2_UHS_SDR25    0x0001U
#define SDHCI_HOST_CONTROL2_UHS_SDR50    0x0002U
#define SDHCI_HOST_CONTROL2_UHS_SDR104   0x0003U
#define SDHCI_HOST_CONTROL2_UHS_DDR50    0x0004U
#define SDHCI_HOST_CONTROL2_UHS_HS400    0x0005U
#define SDHCI_HOST_CONTROL2_1V8_ENABLE   (1U << 3)
#define SDHCI_HOST_CONTROL2_DRIVER_MASK  (0x3U << 4)
// Execute tuning. Set by the driver to start tuning. The host clears it once
// the tuning has ended, with or without a sampling point that works (SD Host
// Controller specification 3.00, "Sampling Clock Tuning").
#define SDHCI_HOST_CONTROL2_EXEC_TUNING  (1U << 6)
// Sampling clock select. Set by the host when tuning ended with a sampling
// point that works, and used from then on. Clearing it returns the host to
// its fixed sampling point.
#define SDHCI_HOST_CONTROL2_TUNED_CLOCK  (1U << 7)
#define SDHCI_HOST_CONTROL2_UHS2_ENABLE  (1U << 8)
#define SDHCI_HOST_CONTROL2_ADMA2_26BIT  (1U << 10)
#define SDHCI_HOST_CONTROL2_CMD23_ENABLE (1U << 11)
// Selects the version 4 register layout and the 16-byte 64-bit ADMA2 entry.
#define SDHCI_HOST_CONTROL2_V4_MODE      (1U << 12)
#define SDHCI_HOST_CONTROL2_64BIT_V4     (1U << 13)
#define SDHCI_HOST_CONTROL2_ASYNC_INT    (1U << 14)
#define SDHCI_HOST_CONTROL2_PRESET_ENABLE (1U << 15)

// Capabilities, low word [32]. Read only.
#define SDHCI_CAPABILITIES                  0x40U
// Timeout clock frequency in kHz, or in MHz when the unit bit is set.
#define SDHCI_CAPS_TIMEOUT_CLOCK_MASK       0x0000003FU
#define SDHCI_CAPS_TIMEOUT_CLOCK_MHZ        (1U << 7)
// Base clock in MHz. Version 2 uses bits 13:8, version 3 and later bits 15:8.
// Zero means the host does not say, and the slot must supply it.
#define SDHCI_CAPS_BASE_CLOCK_SHIFT         8U
#define SDHCI_CAPS_BASE_CLOCK_MASK_V2       (0x3FU << SDHCI_CAPS_BASE_CLOCK_SHIFT)
#define SDHCI_CAPS_BASE_CLOCK_MASK_V3       (0xFFU << SDHCI_CAPS_BASE_CLOCK_SHIFT)
// Maximum block length: 0 = 512, 1 = 1024, 2 = 2048 bytes. 3 is reserved.
#define SDHCI_CAPS_MAX_BLOCK_SHIFT          16U
#define SDHCI_CAPS_MAX_BLOCK_MASK           (0x3U << SDHCI_CAPS_MAX_BLOCK_SHIFT)
#define SDHCI_CAPS_8BIT                     (1U << 18)
#define SDHCI_CAPS_ADMA2                    (1U << 19)
#define SDHCI_CAPS_HIGH_SPEED               (1U << 21)
#define SDHCI_CAPS_SDMA                     (1U << 22)
#define SDHCI_CAPS_SUSPEND                  (1U << 23)
#define SDHCI_CAPS_VOLTAGE_330              (1U << 24)
#define SDHCI_CAPS_VOLTAGE_300              (1U << 25)
#define SDHCI_CAPS_VOLTAGE_180              (1U << 26)
// 64-bit addressing in version 4 mode. Not used by this driver.
#define SDHCI_CAPS_64BIT_V4                 (1U << 27)
// 64-bit addressing in version 3 mode: the 12-byte ADMA2 entry.
#define SDHCI_CAPS_64BIT_V3                 (1U << 28)
#define SDHCI_CAPS_ASYNC_INTERRUPT          (1U << 29)
// Slot type: 0 = removable, 1 = embedded (soldered device), 2 = shared bus.
#define SDHCI_CAPS_SLOT_TYPE_SHIFT          30U
#define SDHCI_CAPS_SLOT_TYPE_MASK           (0x3U << SDHCI_CAPS_SLOT_TYPE_SHIFT)
#define SDHCI_CAPS_SLOT_REMOVABLE           0U
#define SDHCI_CAPS_SLOT_EMBEDDED            1U
#define SDHCI_CAPS_SLOT_SHARED              2U

// Capabilities, high word [32]. Read only. Version 3 and later.
#define SDHCI_CAPABILITIES1                 0x44U
// The SD UHS-I bus speed modes the host supports. Each needs 1.8 V
// signaling.
#define SDHCI_CAPS1_SDR50                   (1U << 0)
// SDR104: 1.8 V signaling up to 208 MHz with tuning. MMC HS200 runs in this
// mode, so this bit is how a host says it can run HS200.
#define SDHCI_CAPS1_SDR104                  (1U << 1)
#define SDHCI_CAPS1_DDR50                   (1U << 2)
// Re-tuning timer count, bits 11:8. Zero means no timer. Any other value n
// asks the driver to tune again every 2^(n - 1) seconds. Linux reads this
// field into host->tuning_count in sdhci_setup_host and uses it only in
// re-tuning mode 1. Linux names it SDHCI_RETUNING_TIMER_COUNT_MASK.
#define SDHCI_CAPS1_RETUNING_TIMER_SHIFT    8U
#define SDHCI_CAPS1_RETUNING_TIMER_MASK     (0xFU << SDHCI_CAPS1_RETUNING_TIMER_SHIFT)
// Use Tuning for SDR50: the host must tune its sampling point at SDR50 as
// well. Linux names it SDHCI_USE_SDR50_TUNING.
#define SDHCI_CAPS1_SDR50_TUNING            (1U << 13)
// Re-tuning mode, bits 15:14: how the host says that it wants to be tuned
// again. Linux names the field SDHCI_RETUNING_MODE_MASK and the values
// SDHCI_TUNING_MODE_1 to SDHCI_TUNING_MODE_3. In mode 1 Linux tunes again
// when the re-tuning timer runs out (sdhci_execute_tuning). In modes 2 and
// 3 Linux enables the re-tuning event (SDHCI_INT_RETUNING) instead
// (sdhci_set_default_irqs). Value 3 is not named by Linux.
#define SDHCI_CAPS1_RETUNING_MODE_SHIFT     14U
#define SDHCI_CAPS1_RETUNING_MODE_MASK      (0x3U << SDHCI_CAPS1_RETUNING_MODE_SHIFT)
#define SDHCI_CAPS1_RETUNING_MODE_1         0U
#define SDHCI_CAPS1_RETUNING_MODE_2         1U
#define SDHCI_CAPS1_RETUNING_MODE_3         2U
// Programmable clock multiplier minus one. Zero means no programmable clock.
#define SDHCI_CAPS1_CLOCK_MULTIPLIER_SHIFT  16U
#define SDHCI_CAPS1_CLOCK_MULTIPLIER_MASK   (0xFFU << SDHCI_CAPS1_CLOCK_MULTIPLIER_SHIFT)

// Maximum current [32]. Read only. One byte per voltage, in steps of 4 mA.
// Zero means the host does not say.
#define SDHCI_MAX_CURRENT                   0x48U
#define SDHCI_MAX_CURRENT_330_SHIFT         0U
#define SDHCI_MAX_CURRENT_300_SHIFT         8U
#define SDHCI_MAX_CURRENT_180_SHIFT         16U
#define SDHCI_MAX_CURRENT_FIELD_MASK        0xFFU
#define SDHCI_MAX_CURRENT_STEP_MA           4U

// ADMA error status [8]. Read only. Valid when SDHCI_INT_ADMA is set.
// The state says where the engine stopped. With ST_FDS (1, fetching a
// descriptor) SDHCI_ADMA_ADDRESS points at the faulty descriptor. With ST_STOP
// (0) and ST_TFR (3, moving data) it points at the entry after the faulty one.
#define SDHCI_ADMA_ERROR_STATUS             0x54U
#define SDHCI_ADMA_ERROR_STATE_MASK         0x03U
#define SDHCI_ADMA_ERROR_STATE_STOP         0x00U
#define SDHCI_ADMA_ERROR_STATE_FETCH        0x01U
#define SDHCI_ADMA_ERROR_STATE_TRANSFER     0x03U
#define SDHCI_ADMA_ERROR_LENGTH_MISMATCH    (1U << 2)

// ADMA system address [32 + 32]. The device address of the descriptor table
// before the transfer starts, and of the current descriptor after an error.
// Write the high word only with the 64-bit format. Write the low word last.
#define SDHCI_ADMA_ADDRESS                  0x58U
#define SDHCI_ADMA_ADDRESS_HIGH             0x5CU

// Slot interrupt status [16]. Read only. Bits 7:0 show which slots of a
// multi-slot host have a pending interrupt. Every slot's window repeats it.
#define SDHCI_SLOT_INTERRUPT_STATUS         0xFCU
#define SDHCI_SLOT_INTERRUPT_MASK           0x00FFU

// Host controller version [16]. Read only. Bits 7:0 are the specification
// version, bits 15:8 the vendor's own revision number.
#define SDHCI_HOST_VERSION                  0xFEU
#define SDHCI_HOST_VERSION_SPEC_MASK        0x00FFU
#define SDHCI_HOST_VERSION_VENDOR_SHIFT     8U
#define SDHCI_HOST_VERSION_VENDOR_MASK      0xFF00U
#define SDHCI_SPEC_100                      0x00U
#define SDHCI_SPEC_200                      0x01U
#define SDHCI_SPEC_300                      0x02U
#define SDHCI_SPEC_400                      0x03U
#define SDHCI_SPEC_410                      0x04U
#define SDHCI_SPEC_420                      0x05U

// PCI slot information, in PCI configuration space rather than the register
// window [8]. Bits 2:0 give the BAR of the first slot, bits 6:4 the number of
// slots minus one. Slot N uses BAR (first + N). Read it with DeviceBusReadConfig.
#define SDHCI_PCI_SLOT_INFO                 0x40U
#define SDHCI_PCI_SLOT_INFO_FIRST_BAR_MASK  0x07U
#define SDHCI_PCI_SLOT_INFO_SLOTS_SHIFT     4U
#define SDHCI_PCI_SLOT_INFO_SLOTS_MASK      (0x7U << SDHCI_PCI_SLOT_INFO_SLOTS_SHIFT)

#endif //!__SDHCI_REGISTERS_H__
