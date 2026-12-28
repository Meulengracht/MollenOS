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
 * Registers of the DesignWare I2C core inside an Intel LPSS function (LPSS is Intel's
 * name for the block that holds the serial controllers of a PC chipset). All of them are
 * in BAR0 of the PCI function, 32 bits wide. The names and values are those of Linux
 * v6.12: drivers/mfd/intel-lpss.c for the LPSS block, and
 * drivers/i2c/busses/i2c-designware-core.h for the core.
 */

#ifndef __DESIGNWARE_I2C_REGISTERS_H__
#define __DESIGNWARE_I2C_REGISTERS_H__

#define DESIGNWARE_REGISTER_SIZE 4U

// What a register reads when the function does not answer.
#define DESIGNWARE_NO_ANSWER 0xFFFFFFFFU

/******************************************************************************
 * The LPSS block at offset 0x200.
 *****************************************************************************/

// The two reset lines, active when 0: bits 1:0 for the core and bit 2 for the DMA
// engine beside it. Linux writes 0 and then all three bits (intel_lpss_init_dev).
#define LPSS_RESETS         0x204U
#define LPSS_RESETS_RELEASE 0x7U

// The address of BAR0, low half first. The block needs it after every reset
// (intel_lpss_set_remap_addr).
#define LPSS_REMAP_LOW  0x240U
#define LPSS_REMAP_HIGH 0x244U

// What the function is. Bits 7:4 are the type, and 0 is I2C (intel_lpss_assign_devs).
#define LPSS_CAPABILITIES            0x2FCU
#define LPSS_CAPABILITIES_TYPE(Caps) (((Caps) >> 4) & 0xFU)
#define LPSS_TYPE_I2C                0U

// The driver uses the core (0x200 bytes) and the LPSS block (0x100 bytes).
#define DESIGNWARE_REGISTERS_END 0x300U

/******************************************************************************
 * The I2C core at offset 0.
 *****************************************************************************/

// Mode of the core. It may only change while the core is disabled.
#define DW_CON                0x00U
#define DW_CON_MASTER         0x0001U
#define DW_CON_SPEED_STANDARD 0x0002U
#define DW_CON_SPEED_FAST     0x0004U
#define DW_CON_RESTART        0x0020U
#define DW_CON_SLAVE_OFF      0x0040U
// The core ends a bus that hangs by itself. Linux keeps the bit as firmware left it.
#define DW_CON_BUS_CLEAR      0x0800U

// The 7-bit address of the target. Only written while the core is disabled.
#define DW_TARGET 0x04U

// A write adds one command to the transmit FIFO: a byte to send, or DW_COMMAND_READ to
// receive one. STOP ends the transfer after this byte. RESTART sends a repeated START
// before it. A read takes one byte from the receive FIFO.
#define DW_COMMAND         0x10U
#define DW_COMMAND_READ    0x0100U
#define DW_COMMAND_STOP    0x0200U
#define DW_COMMAND_RESTART 0x0400U
#define DW_COMMAND_BYTE    0x00FFU

// How long the clock line is high and low, in cycles of the source clock.
#define DW_STANDARD_HIGH 0x14U
#define DW_STANDARD_LOW  0x18U
#define DW_FAST_HIGH     0x1CU
#define DW_FAST_LOW      0x20U

// The events. EVENTS shows those that MASK lets through, RAW_EVENTS all of them.
#define DW_EVENTS     0x2CU
#define DW_EVENT_MASK 0x30U
#define DW_RAW_EVENTS 0x34U
#define DW_EVENT_RECEIVE_UNDER 0x0001U
#define DW_EVENT_RECEIVE_OVER  0x0002U
#define DW_EVENT_RECEIVE_FULL  0x0004U
#define DW_EVENT_TRANSMIT_OVER 0x0008U
// The transmit FIFO is at its threshold or below.
#define DW_EVENT_TRANSMIT_EMPTY 0x0010U
// The core ended the transfer. DW_ABORT_SOURCE says why.
#define DW_EVENT_ABORT 0x0040U
#define DW_EVENT_STOP  0x0200U
// The core holds the clock line low as its FIFO is empty.
#define DW_EVENT_ON_HOLD 0x2000U

// The FIFO errors, which the driver never causes.
#define DW_EVENT_FIFO_ERRORS (DW_EVENT_RECEIVE_UNDER | DW_EVENT_RECEIVE_OVER | DW_EVENT_TRANSMIT_OVER)

// Fill levels at which the FIFO events come.
#define DW_RECEIVE_THRESHOLD  0x38U
#define DW_TRANSMIT_THRESHOLD 0x3CU

// A read clears events: all of them, or the one in the name.
#define DW_CLEAR_ALL           0x40U
#define DW_CLEAR_RECEIVE_UNDER 0x44U
#define DW_CLEAR_RECEIVE_OVER  0x48U
#define DW_CLEAR_TRANSMIT_OVER 0x4CU
// This one also clears DW_ABORT_SOURCE.
#define DW_CLEAR_ABORT 0x54U
#define DW_CLEAR_STOP  0x60U

#define DW_ENABLE       0x6CU
#define DW_ENABLE_ON    0x1U
// Ends the running transfer. The core clears the bit when it is done, and ignores it
// while it is disabled.
#define DW_ENABLE_ABORT 0x2U
// Bit 0 says whether the core is really on. It can stay set for a while after a disable.
#define DW_ENABLE_STATUS 0x9CU

#define DW_STATUS                 0x70U
#define DW_STATUS_ACTIVE          0x01U
#define DW_STATUS_MASTER_ACTIVE   0x20U
// As DW_EVENT_ON_HOLD.
#define DW_STATUS_HOLDS_CLOCK     0x80U

// How many entries the FIFOs hold now.
#define DW_TRANSMIT_LEVEL 0x74U
#define DW_RECEIVE_LEVEL  0x78U

// How long the data line stays after the clock falls: bits 15:0 for bytes sent, bits
// 23:16 for bytes received. Exists from version 1.11 on (the ASCII text "111*").
#define DW_HOLD              0x7CU
#define DW_HOLD_RECEIVE_ONE  0x00010000U
#define DW_HOLD_RECEIVE_MASK 0x00FF0000U
#define DW_HOLD_MASK         0x00FFFFFFU
#define DW_HOLD_VERSION      0x3131312AU

// Why the core ended a transfer.
#define DW_ABORT_SOURCE           0x80U
#define DW_ABORT_ADDRESS_NACK     0x0001U
#define DW_ABORT_DATA_NACK        0x0008U
#define DW_ABORT_ARBITRATION_LOST 0x1000U

// What the core was built with: bits 15:8 are the entries of the receive FIFO less 1,
// and bits 23:16 those of the transmit FIFO less 1.
#define DW_PARAMETERS                       0xF4U
#define DW_PARAMETERS_RECEIVE_DEPTH(Value)  ((((Value) >> 8) & 0xFFU) + 1U)
#define DW_PARAMETERS_TRANSMIT_DEPTH(Value) ((((Value) >> 16) & 0xFFU) + 1U)
// The smallest FIFO that the core can be built with (i2c_dw_set_fifo_size).
#define DW_DEPTH_MINIMUM 2U

#define DW_VERSION        0xF8U
#define DW_TYPE           0xFCU
#define DW_TYPE_DESIGNWARE 0x44570140U

#endif //!__DESIGNWARE_I2C_REGISTERS_H__
