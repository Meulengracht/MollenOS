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
 * - https://github.com/raspberrypi/linux/blob/rpi-6.18.y/include/dt-bindings/clock/rp1.h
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

// Clock IDs that a device tree uses to name the clocks of the RP1 clock block
// ("raspberrypi,rp1-clocks"), from the Linux device tree header for RP1
// clocks (RP1_CLK_SYS, RP1_CLK_UART, RP1_CLK_ETH and RP1_CLK_ETH_TSU). The
// rp1 driver (modules/platform/rp1) runs these clocks. deviced only checks
// that a UART and the Ethernet MAC name the clocks it expects.
#define RP1_CLOCK_ID_SYS          12
#define RP1_CLOCK_ID_UART         15
#define RP1_CLOCK_ID_ETH          16
#define RP1_CLOCK_ID_ETH_TSU      29

#endif //!__DEVICED_RP1_REGISTERS_H__
