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
 * Registers of the Broadcom BSC I2C controller behind the DDC lines of the
 * HDMI ports (BCM2711 and BCM2712). Every register is 32 bits wide.
 *
 * The offsets, bits and speeds were read from Linux's
 * drivers/i2c/busses/i2c-brcmstb.c, branch rpi-6.12.y of the Raspberry Pi
 * kernel, on 2026-12-22. Each group names the structure, table or function
 * it comes from. No public manual of the block is known to us.
 */

#ifndef __BRCMSTB_I2C_REGISTERS_H__
#define __BRCMSTB_I2C_REGISTERS_H__

// Register offsets: struct bsc_regs.
#define BSC_CHIP_ADDRESS 0x00U
#define BSC_DATA_IN(n)   (0x04U + ((n) * 4U)) // bytes to write to the bus, n is 0 to 7
#define BSC_COUNT        0x24U
#define BSC_CONTROL      0x28U
#define BSC_ENABLE       0x2CU
#define BSC_DATA_OUT(n)  (0x30U + ((n) * 4U)) // bytes read from the bus, n is 0 to 7
#define BSC_CONTROL_HIGH 0x50U

// The end of the last register (SCL_PARAM at 0x54, which nobody uses). The
// trees of the Raspberry Pi 5 give the range exactly this length.
#define BSC_REGISTERS_END 0x58U
#define BSC_REGISTER_SIZE 4U

// Bytes of one data register and of one step: brcmstb_i2c_xfer and
// brcmstb_i2c_get_data_regsz. Both Raspberry Pi controllers have eight data
// registers of 4 bytes. Byte 0 of a step is in bits 0 to 7 of register 0
// (brcmstb_i2c_xfer_bsc_data).
#define BSC_DATA_REGISTER_BYTES 4U
#define BSC_STEP_BYTES          32U

// BSC_CHIP_ADDRESS holds the address as it goes over the bus: the 7-bit
// address in bits 1 to 7, and bit 0 set for a read (brcmstb_i2c_do_addr).
#define BSC_ADDRESS_SHIFT 1U
#define BSC_ADDRESS_READ  0x01U

// BSC_CONTROL (the BSC_CTL_REG_* masks). The low two bits give the direction
// of a step, 0 for a write and 1 for a read (brcmstb_i2c_xfer_bsc_data).
#define BSC_CONTROL_READ             0x01U
#define BSC_CONTROL_SPEED_SHIFT      4U
#define BSC_CONTROL_INTERRUPT_ENABLE 0x40U
#define BSC_CONTROL_DIVIDE_CLOCK     0x80U

// BSC_ENABLE (the BSC_IIC_EN_* masks). START begins a step, and writing 0 ends
// it. DONE is set by the hardware at the end of a step, NACK when a byte or
// the address got no acknowledge (brcmstb_send_i2c_cmd).
#define BSC_ENABLE_START 0x01U
#define BSC_ENABLE_DONE  0x02U
#define BSC_ENABLE_NACK  0x04U

// The conditions on the bus around a step (the COND_* masks, used by
// brcmstb_i2c_xfer). Linux does not explain them. The meaning here follows
// from the names and from how that function combines them.
#define BSC_ENABLE_NO_STOP  0x10U // the bus is kept after the step
#define BSC_ENABLE_NO_START 0x20U // the step goes on with the same message
#define BSC_ENABLE_RESTART  0x40U // a repeated START follows the step

// BSC_CONTROL_HIGH: the data registers are 4 bytes wide
// (brcmstb_i2c_set_bsc_reg_defaults).
#define BSC_CONTROL_HIGH_WIDE_DATA 0x40U

// The "auto-i2c" range of the Raspberry Pi 4: the HDMI block's own EDID
// reader, which shares the controller (bcm2711_release_bsc). Writing RELEASE
// takes the controller from that reader.
#define BSC_AUTO_CONTROL         0x26CU
#define BSC_AUTO_CONTROL_RELEASE 0x02U
#define BSC_AUTO_REGISTERS_END   0x270U

#endif //!__BRCMSTB_I2C_REGISTERS_H__
