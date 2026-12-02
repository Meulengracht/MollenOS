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
 * Hardware constants of the RP1 chip, the I/O controller of the Raspberry Pi 5.
 * RP1 is one PCI device. Its hardware blocks (Ethernet, GPIO, clocks and more)
 * sit in the memory of BAR1. For the files in bus/rp1 only.
 *
 * Offsets inside a block count bytes from the start of the register range
 * that firmware gives for that block. Names follow the Linux drivers where
 * they exist. References:
 * - Raspberry Pi RP1 peripherals datasheet.
 * - https://github.com/raspberrypi/linux/blob/rpi-6.18.y/drivers/mfd/rp1.c
 * - https://github.com/raspberrypi/linux/blob/rpi-6.18.y/drivers/clk/clk-rp1.c
 * - https://github.com/raspberrypi/linux/blob/rpi-6.18.y/drivers/pinctrl/pinctrl-rp1.c
 */

#ifndef __DEVICED_RP1_REGISTERS_H__
#define __DEVICED_RP1_REGISTERS_H__

// PCI identity of RP1. Vendor ID 0x1de4 belongs to Raspberry Pi Ltd.
#define RP1_VENDOR_ID        0x1de4
#define RP1_DEVICE_ID        0x0001

// The SYSINFO block at the start of BAR1. Its CHIP_ID register tells the RP1
// revision. The PCI revision ID does not: a C0 part on a Compute Module 5
// reports revision 0, and Linux's RP1 driver never reads it either. Only C0
// has the register and firmware formats this code supports.
#define RP1_SYSINFO_BAR      1
#define RP1_SYSINFO_OFFSET   0x0U
#define RP1_SYSINFO_LENGTH   0x8U
#define RP1_SYSINFO_CHIP_ID  0x0U
#define RP1_CHIP_ID_C0       0x20001927U

// RP1's peripheral-control registers (APBS) occupy 0x1000 bytes at this offset
// inside BAR1. A PCI Base Address Register (BAR) describes a device address
// range. BAR1 is the second slot, counted from zero.
#define RP1_PCIE_APBS_BAR    1
#define RP1_PCIE_APBS_OFFSET 0x108000U
#define RP1_PCIE_APBS_LENGTH 0x1000U

// Interrupt registers, at the start of APBS. Each interrupt source has one
// 32-bit configuration register. Source n has its register at 0x8 + 4 * n.
// Linux calls these registers MSIX_CFG.
// Every register can also be written at two other addresses: register offset
// plus RP1_IRQ_SET sets the bits that are 1 in the written value, and register
// offset plus RP1_IRQ_CLEAR clears them. The other bits keep their value.
#define RP1_IRQ_CFG(source) (0x8U + 4U * (source))
#define RP1_IRQ_SET          0x800U
#define RP1_IRQ_CLEAR        0xc00U

// Bit 0 (ENABLE) lets the source send its PCI interrupt message.
#define RP1_IRQ_ENABLE       1U
// Bit 2 (IACK) acknowledges a level-triggered interrupt. Write it through
// RP1_IRQ_SET once the device has been handled. RP1 then sends a new message
// if the source is still active.
#define RP1_IRQ_IACK        (1U << 2)
// Bit 3 (IACK_EN) makes the source level-triggered. After sending a message,
// RP1 waits for IACK before it sends the next one. Clear it for edge-triggered
// sources.
#define RP1_IRQ_IACK_ENABLE (1U << 3)

// How an interrupt source signals, as the device tree gives it in the second
// cell of an RP1 interrupt entry. These are the standard device tree values,
// IRQ_TYPE_EDGE_RISING and IRQ_TYPE_LEVEL_HIGH in Linux.
// A rising edge interrupts once when the signal changes from low to high. A
// high level interrupts for as long as the signal stays high.
#define RP1_TRIGGER_RISING_EDGE 1
#define RP1_TRIGGER_LEVEL_HIGH  4

// Clock controller block ("raspberrypi,rp1-clocks"), firmware register range 0.
// Each clock output has a control register (CTRL) and an integer divider
// register (DIV_INT).
#define RP1_CLOCKS_RANGE          0
#define RP1_CLK_SYS_CTRL          0x014U
#define RP1_CLK_SYS_DIV_INT       0x018U
#define RP1_CLK_ETH_CTRL          0x064U
#define RP1_CLK_ETH_DIV_INT       0x068U
#define RP1_CLK_ETH_TSU_CTRL      0x134U
#define RP1_CLK_ETH_TSU_DIV_INT   0x138U

// CTRL fields. Bits 1:0 (SRC) select the main input of clk_sys. Bits 9:5
// (AUXSRC) select the auxiliary input. Bit 11 (ENABLE) turns the output on.
// Bit 28 (ENABLED) is read-only and tells whether the output runs, so it
// follows ENABLE after a write. Seen on a Compute Module 5: CLK_UART_CTRL
// read 0x10000840, and after writing 0x10000040 it read back 0x40.
#define RP1_CLK_CTRL_SRC_MASK     0x3U
#define RP1_CLK_CTRL_AUXSRC_MASK  0x3e0U
#define RP1_CLK_CTRL_ENABLE       (1U << 11)
#define RP1_CLK_CTRL_ENABLED      (1U << 28)

// clk_sys main input 2 is the SYS PLL. A DIV_INT value of 1 passes the input
// clock through without dividing it.
#define RP1_CLK_SYS_SRC_PLL_SYS   2
#define RP1_CLK_DIV_INT_ONE       1

// SYS PLL registers, in the clock controller block. A PLL multiplies the
// 50 MHz crystal (XOSC) up to a fast internal clock (the VCO), and output
// dividers turn that into the clocks used by the chip.
// CS: bit 31 (LOCK) is set once the PLL runs stable. Bits 5:0 (REFDIV) divide
//     the crystal before it enters the PLL.
// PWR: power-down bits. Bit 0 (PD) stops the PLL, bit 3 (POSTDIVPD) stops the
//     primary output dividers and bit 5 (VCOPD) stops the VCO.
// FBDIV_INT and FBDIV_FRAC: the integer and fraction parts of the VCO
//     multiplier.
// PRIM: the primary output divides the VCO by POSTDIV1 (bits 18:16) times
//     POSTDIV2 (bits 14:12).
// SEC: the secondary output divides the VCO by DIV (bits 12:8). Bit 16 (RST)
//     holds that output in reset.
#define RP1_PLL_SYS_CS            0x8000U
#define RP1_PLL_SYS_PWR           0x8004U
#define RP1_PLL_SYS_FBDIV_INT     0x8008U
#define RP1_PLL_SYS_FBDIV_FRAC    0x800cU
#define RP1_PLL_SYS_PRIM          0x8010U
#define RP1_PLL_SYS_SEC           0x8014U
#define RP1_PLL_CS_LOCK           0x80000000U
#define RP1_PLL_CS_REFDIV_MASK    0x3fU
#define RP1_PLL_PWR_PD            0x01U
#define RP1_PLL_PWR_POSTDIVPD     0x08U
#define RP1_PLL_PWR_VCOPD         0x20U
#define RP1_PLL_PRIM_POSTDIV1_SHIFT 16
#define RP1_PLL_PRIM_POSTDIV2_SHIFT 12
#define RP1_PLL_PRIM_POSTDIV_MASK 7U
#define RP1_PLL_SEC_DIV_MASK      0x1f00U
#define RP1_PLL_SEC_RST           0x10000U

// The SYS PLL setup that firmware leaves and that the Ethernet clocks need.
// 50 MHz / REFDIV 1 * FBDIV 20 gives a 1 GHz VCO. The primary output divides it
// by 5 for 200 MHz. The secondary output divides it by 8 for 125 MHz.
#define RP1_XOSC_RATE_HZ          50000000
#define RP1_PLL_REFDIV_ONE        1U
#define RP1_PLL_SYS_FBDIV_1GHZ    20
#define RP1_PLL_SYS_FBDIV_FRAC_NONE 0
#define RP1_PLL_SYS_PRIM_DIVIDER  5
#define RP1_PLL_SYS_SEC_DIV_125MHZ 0x800U

// Rate of clk_sys in the setup above: the 1 GHz VCO divided by the primary
// divider of 5, with a clk_sys DIV_INT of 1. Valid only once the Ethernet
// clock check has confirmed that setup.
#define RP1_CLK_SYS_RATE_HZ       200000000U

// The clock controller range must reach the end of the SEC register.
#define RP1_CLOCKS_MINIMUM_LENGTH (RP1_PLL_SYS_SEC + 4U)

// clk_uart, the reference clock of the six PL011 UARTs (uart0 to uart5). It has no main
// input, only the auxiliary one, so SRC is not used. AUXSRC 2 selects the
// crystal (XOSC). DIV_INT is an 8-bit divider, where 1 passes the input
// through. Linux limits the output to 100 MHz.
#define RP1_CLK_UART_CTRL         0x054U
#define RP1_CLK_UART_DIV_INT      0x058U
#define RP1_CLK_UART_AUXSRC_XOSC  (2U << 5)
#define RP1_CLK_UART_DIV_INT_MASK 0xffU
#define RP1_CLK_UART_MAX_RATE_HZ  100000000U

// The UART clock setup only needs the clock controller range up to DIV_INT.
#define RP1_CLOCKS_UART_MINIMUM_LENGTH (RP1_CLK_UART_DIV_INT + 4U)

// Clock IDs that a device tree uses to name RP1 clocks, from the Linux device
// tree header for RP1 clocks (RP1_PLL_SYS_PRI_PH, RP1_CLK_SYS, RP1_CLK_UART,
// RP1_CLK_ETH and RP1_CLK_ETH_TSU). The phase output of the SYS PLL is the
// register clock ("apb_pclk") of the UARTs.
#define RP1_CLOCK_ID_SYS_PHASE    6
#define RP1_CLOCK_ID_SYS          12
#define RP1_CLOCK_ID_UART         15
#define RP1_CLOCK_ID_ETH          16
#define RP1_CLOCK_ID_ETH_TSU      29

// GPIO block ("raspberrypi,rp1-gpio"). Firmware gives three register ranges:
// 0 for the GPIO control registers, 1 for RIO (registered I/O) and 2 for the
// pad registers. The pins are split into banks, each 0x4000 bytes apart in the
// control range and in the pad range. Bank 0 holds GPIO 0-27 and bank 1
// holds GPIO 28-33.
#define RP1_GPIO_CONTROL_RANGE    0
#define RP1_GPIO_PADS_RANGE       2
#define RP1_GPIO_BANK_STRIDE      0x4000U

// In the control range, each pin has a STATUS and a CTRL register (8 bytes per
// pin). In the pad range, the first 4 bytes of a bank are not a pin register
// (the RP1 datasheet lists a voltage select register there). One 4-byte
// register per pin follows them.
#define RP1_GPIO_CTRL(bank, pin)  ((bank) * RP1_GPIO_BANK_STRIDE + (pin) * 8U + 4U)
#define RP1_PADS_GPIO(bank, pin)  ((bank) * RP1_GPIO_BANK_STRIDE + 4U + (pin) * 4U)

// GPIO32 is pin 4 of bank 1. The Raspberry Pi 5 uses it as the Ethernet PHY
// reset line.
#define RP1_GPIO32_CTRL           RP1_GPIO_CTRL(1U, 4U)
#define RP1_GPIO32_PAD            RP1_PADS_GPIO(1U, 4U)
#define RP1_GPIO32_CTRL_MINIMUM_LENGTH (RP1_GPIO32_CTRL + 4U)
#define RP1_GPIO32_PAD_MINIMUM_LENGTH  (RP1_GPIO32_PAD + 4U)

// CTRL fields. Bits 4:0 (FUNCSEL) pick the function that drives the pin.
// Function 5 is plain GPIO, driven by RIO. Bits 13:12 (OUTOVER) can force the
// output value: 2 drives the pin low and 3 drives it high. Bits 15:14 (OEOVER)
// can force the output driver: 3 always enables it.
// Setting OUTOVER_LOW_TO_HIGH on top of OUTOVER_LOW gives OUTOVER_HIGH.
#define RP1_GPIO_CTRL_FUNCSEL_MASK  0x0000001fU
#define RP1_GPIO_CTRL_FUNCSEL_GPIO  0x00000005U
#define RP1_GPIO_CTRL_OUTOVER_MASK  0x00003000U
#define RP1_GPIO_CTRL_OUTOVER_LOW   0x00002000U
#define RP1_GPIO_CTRL_OUTOVER_HIGH  0x00003000U
#define RP1_GPIO_CTRL_OUTOVER_LOW_TO_HIGH (RP1_GPIO_CTRL_OUTOVER_HIGH ^ RP1_GPIO_CTRL_OUTOVER_LOW)
#define RP1_GPIO_CTRL_OEOVER_MASK   0x0000c000U
#define RP1_GPIO_CTRL_OEOVER_ENABLE 0x0000c000U

// Pad register fields. Bits 3:2 (PULL) select the bias resistor: 0 for none,
// 1 for pull-down and 2 for pull-up. Bit 6 (IE) enables the input buffer.
// Bit 7 (OD) disables the output driver of the pin.
#define RP1_PADS_PULL_MASK        0x0cU
#define RP1_PADS_PULL_NONE        0x00U
#define RP1_PADS_PULL_DOWN        0x04U
#define RP1_PADS_PULL_UP          0x08U
#define RP1_PADS_INPUT_ENABLE     0x40U
#define RP1_PADS_OUTPUT_DISABLE   0x80U

// UART0 pins. GPIO 14 to 17 (bank 0) carry TX, RX, CTS and RTS of UART0
// when FUNCSEL is 4. The pin function table is in pinctrl-rp1.c.
#define RP1_GPIO_UART0_FIRST      14U
#define RP1_GPIO_UART0_LAST       17U
#define RP1_GPIO_CTRL_FUNCSEL_UART0 0x00000004U
#define RP1_GPIO_UART0_CTRL_MINIMUM_LENGTH (RP1_GPIO_CTRL(0U, RP1_GPIO_UART0_LAST) + 4U)
#define RP1_GPIO_UART0_PAD_MINIMUM_LENGTH  (RP1_PADS_GPIO(0U, RP1_GPIO_UART0_LAST) + 4U)

#endif //!__DEVICED_RP1_REGISTERS_H__
