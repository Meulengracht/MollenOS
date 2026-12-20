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
 * Hardware constants of the RP1 chip that this driver uses. RP1 is the I/O
 * chip of the Raspberry Pi 5 and the Compute Module 5. It sits behind PCIe as
 * one PCI device, and its blocks (clocks, GPIO, UARTs, Ethernet and more) are
 * register ranges inside that device. deviced publishes each block as a
 * device of its own and gives the driver the register range of the block.
 *
 * Offsets count bytes from the start of the register range of the block.
 * Names follow the Linux drivers. References:
 * - Raspberry Pi RP1 peripherals datasheet.
 * - https://github.com/raspberrypi/linux/blob/rpi-6.12.y/drivers/clk/clk-rp1.c
 * - Linux's include/dt-bindings/clock/rp1.h for the clock numbers.
 */

#ifndef __RP1_REGISTERS_H__
#define __RP1_REGISTERS_H__

// PCI identity of RP1, as deviced reports it for the parent of every RP1
// block. Vendor ID 0x1de4 belongs to Raspberry Pi Ltd. The PCI revision does
// not tell the RP1 revision (a C0 part reports 0), so it is not checked here.
// deviced attaches its RP1 bus only to a C0 part, which it tells from the
// CHIP_ID register outside the blocks this driver gets.
#define RP1_PCI_VENDOR_ID 0x1de4U
#define RP1_PCI_DEVICE_ID 0x0001U

// Every register of the clock block is 32 bits wide.
#define RP1_REGISTER_WIDTH 4U

/////////////////////////////////////////////////////////////////////////////
// Clock block ("raspberrypi,rp1-clocks"), register range 0 of its node.

// Each clock output has a control register (CTRL) and an integer divider
// register (DIV_INT). An output runs at the rate of its input divided by
// DIV_INT. A DIV_INT of 1 passes the input through.
#define RP1_CLK_SYS_CTRL        0x014U
#define RP1_CLK_SYS_DIV_INT     0x018U
#define RP1_CLK_UART_CTRL       0x054U
#define RP1_CLK_UART_DIV_INT    0x058U
#define RP1_CLK_ETH_CTRL        0x064U
#define RP1_CLK_ETH_DIV_INT     0x068U
#define RP1_CLK_ETH_TSU_CTRL    0x134U
#define RP1_CLK_ETH_TSU_DIV_INT 0x138U

// CTRL fields:
// - Bits 1:0 (SRC) select the main input. Only clk_sys uses it here.
// - Bits 9:5 (AUXSRC) select the auxiliary input. clk_uart, clk_eth and
//   clk_eth_tsu run from their auxiliary input.
// - Bit 11 (ENABLE) turns the output on.
// - Bit 28 (ENABLED) is read-only. RP1 sets it while the output runs, so it
//   follows ENABLE after a write, and stays clear when the input is stopped.
//   Seen on a Compute Module 5: CLK_UART_CTRL read 0x10000840, and after
//   writing 0x10000040 it read back 0x40.
#define RP1_CLK_CTRL_SRC_MASK    0x3U
#define RP1_CLK_CTRL_AUXSRC_MASK 0x3e0U
#define RP1_CLK_CTRL_ENABLE      (1U << 11)
#define RP1_CLK_CTRL_ENABLED     (1U << 28)

// AUXSRC values, the position of an input in the list of auxiliary inputs
// of each clock in clk-rp1.c:
// - clk_uart: 2 is the crystal (xosc).
// - clk_eth: 0 is the secondary output of the SYS PLL (pll_sys_sec).
// - clk_eth_tsu: 0 is the crystal (xosc).
#define RP1_CLK_UART_AUXSRC_XOSC    (2U << 5)
#define RP1_CLK_ETH_AUXSRC_PLL_SEC  (0U << 5)
#define RP1_CLK_ETH_TSU_AUXSRC_XOSC (0U << 5)

// clk_sys main input 2 is the primary output of the SYS PLL.
#define RP1_CLK_SYS_SRC_PLL_SYS 2U

// DIV_INT of clk_uart is 8 bits wide. The driver changes only those bits.
// The DIV_INT registers of clk_eth and clk_eth_tsu are written whole, as
// deviced did before this driver.
#define RP1_CLK_UART_DIV_INT_MASK 0xffU
#define RP1_CLK_ETH_DIV_INT_MASK  0xffffffffU
#define RP1_CLK_DIV_INT_ONE       1U

// SYS PLL registers. A PLL multiplies the 50 MHz crystal up to a fast
// internal clock (the VCO), and output dividers turn that into the clocks of
// the chip.
// - CS: bit 31 (LOCK) is set once the PLL runs stable. Bits 5:0 (REFDIV)
//   divide the crystal before it enters the PLL.
// - PWR: power-down bits. Bit 0 (PD) stops the PLL, bit 3 (POSTDIVPD) stops
//   the primary output dividers and bit 5 (VCOPD) stops the VCO.
// - FBDIV_INT and FBDIV_FRAC: the integer and fraction parts of the VCO
//   multiplier.
// - PRIM: the primary output divides the VCO by POSTDIV1 (bits 18:16) times
//   POSTDIV2 (bits 14:12).
// - SEC: the secondary output divides the VCO by DIV (bits 12:8). Bit 16
//   (RST) holds that output in reset.
#define RP1_PLL_SYS_CS              0x8000U
#define RP1_PLL_SYS_PWR             0x8004U
#define RP1_PLL_SYS_FBDIV_INT       0x8008U
#define RP1_PLL_SYS_FBDIV_FRAC      0x800cU
#define RP1_PLL_SYS_PRIM            0x8010U
#define RP1_PLL_SYS_SEC             0x8014U
#define RP1_PLL_CS_LOCK             0x80000000U
#define RP1_PLL_CS_REFDIV_MASK      0x3fU
#define RP1_PLL_PWR_PD              0x01U
#define RP1_PLL_PWR_POSTDIVPD       0x08U
#define RP1_PLL_PWR_VCOPD           0x20U
#define RP1_PLL_PRIM_POSTDIV1_SHIFT 16U
#define RP1_PLL_PRIM_POSTDIV2_SHIFT 12U
#define RP1_PLL_PRIM_POSTDIV_MASK   0x7U
#define RP1_PLL_SEC_DIV_SHIFT       8U
#define RP1_PLL_SEC_DIV_MASK        0x1f00U
#define RP1_PLL_SEC_RST             0x10000U

// The SYS PLL setup that the firmware leaves, and the only one this driver
// accepts. 50 MHz / REFDIV 1 * FBDIV 20 gives a 1 GHz VCO. The primary output
// divides it by 5 for 200 MHz. The secondary output divides it by 8 for
// 125 MHz.
#define RP1_XOSC_RATE_HZ            50000000ULL
#define RP1_PLL_SYS_REFDIV_ONE      1U
#define RP1_PLL_SYS_FBDIV_1GHZ      20U
#define RP1_PLL_SYS_FBDIV_FRAC_NONE 0U
#define RP1_PLL_SYS_PRIM_DIVIDER    5U
#define RP1_PLL_SYS_SEC_DIV_125MHZ  (8U << RP1_PLL_SEC_DIV_SHIFT)

// The phase output of the SYS PLL (pll_sys_pri_ph) divides the primary
// output by a fixed 2, as fixed_divider in clk-rp1.c. It is the register
// clock of the UARTs.
#define RP1_PLL_SYS_PHASE_DIVIDER 2U

// The register range of the clock block must reach the end of the SEC
// register, the last register the driver reads.
#define RP1_CLOCKS_MINIMUM_LENGTH (RP1_PLL_SYS_SEC + RP1_REGISTER_WIDTH)

// Clock numbers that a device tree uses to name RP1 clocks, from Linux's
// include/dt-bindings/clock/rp1.h (RP1_PLL_SYS_PRI_PH, RP1_CLK_SYS,
// RP1_CLK_UART, RP1_CLK_ETH and RP1_CLK_ETH_TSU).
#define RP1_CLOCK_SYS_PHASE 6U
#define RP1_CLOCK_SYS       12U
#define RP1_CLOCK_UART      15U
#define RP1_CLOCK_ETH       16U
#define RP1_CLOCK_ETH_TSU   29U

/////////////////////////////////////////////////////////////////////////////
// GPIO and pad block ("raspberrypi,rp1-gpio").
// Range 0 holds CTRL/STATUS registers, range 1 holds RIO (registered I/O)
// with atomic SET (+0x2000) and CLR (+0x3000) aliases, and range 2 holds pads.
// Bank 0: GPIO 0-27. Bank 1: GPIO 28-33. Bank 2: GPIO 34-53.

#define RP1_GPIO_CONTROL_RANGE 0U
#define RP1_GPIO_RIO_RANGE     1U
#define RP1_GPIO_PADS_RANGE    2U
#define RP1_GPIO_RANGE_COUNT   3U

#define RP1_GPIO_BANK_STRIDE   0x4000U
#define RP1_GPIO_BANK1_FIRST   28U
#define RP1_GPIO_BANK2_FIRST   34U
#define RP1_GPIO_COUNT         54U

#define RP1_GPIO_CTRL(bank, pin) ((bank) * RP1_GPIO_BANK_STRIDE + (pin) * 8U + 4U)
#define RP1_PADS_GPIO(bank, pin) ((bank) * RP1_GPIO_BANK_STRIDE + 4U + (pin) * 4U)

#define RP1_RIO_OUT            0x00U
#define RP1_RIO_OE             0x04U
#define RP1_RIO_IN             0x08U
#define RP1_RIO_SET_OFFSET     0x2000U
#define RP1_RIO_CLR_OFFSET     0x3000U
#define RP1_RIO_REG(bank, reg) ((bank) * RP1_GPIO_BANK_STRIDE + (reg))

// Minimum byte lengths needed to reach GPIO 53 (bank 2, pin 19) and bank 2 RIO.
#define RP1_GPIO_CONTROL_MINIMUM_LENGTH (RP1_GPIO_CTRL(2U, 19U) + RP1_REGISTER_WIDTH)
#define RP1_GPIO_RIO_MINIMUM_LENGTH     (RP1_RIO_REG(2U, RP1_RIO_CLR_OFFSET + RP1_RIO_IN) + RP1_REGISTER_WIDTH)
#define RP1_GPIO_PADS_MINIMUM_LENGTH    (RP1_PADS_GPIO(2U, 19U) + RP1_REGISTER_WIDTH)

// CTRL register fields.
#define RP1_GPIO_CTRL_FUNCSEL_MASK  0x0000001fU
#define RP1_GPIO_CTRL_FUNCSEL_VBUS1 0x00000002U
#define RP1_GPIO_CTRL_FUNCSEL_UART0 0x00000004U
#define RP1_GPIO_CTRL_FUNCSEL_GPIO  0x00000005U
#define RP1_GPIO_CTRL_OUTOVER_MASK  0x00003000U
#define RP1_GPIO_CTRL_OEOVER_MASK   0x0000c000U

// Pad register fields.
#define RP1_PADS_PULL_MASK      0x0cU
#define RP1_PADS_PULL_NONE      0x00U
#define RP1_PADS_PULL_DOWN      0x04U
#define RP1_PADS_PULL_UP        0x08U
#define RP1_PADS_INPUT_ENABLE   0x40U
#define RP1_PADS_OUTPUT_DISABLE 0x80U

// Pin ranges allowed for named peripheral functions.
#define RP1_GPIO_UART0_FIRST 14U
#define RP1_GPIO_UART0_LAST  17U
#define RP1_GPIO_VBUS1_FIRST 42U
#define RP1_GPIO_VBUS1_LAST  43U

#endif //!__RP1_REGISTERS_H__
