/**
 * MollenOS
 *
 * Copyright 2011 - 2014, Philip Meulengracht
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
 * Legacy x86 8259 PIC public initialization interface.
 */

#ifndef _X86_PIC_H_
#define _X86_PIC_H_

#include <os/osdefs.h>

/* PIC/EISA I/O ports and bit definitions. */
#define PIC_PORT_PRIMARY        0x20
#define PIC_PORT_SECONDARY      0xA0
#define PIC_PORT_ELCR           0x4D0

#define PIC_REGISTER_ICW1       0x00
#define PIC_REGISTER_ICW2       0x01
#define PIC_REGISTER_ICW3       0x01
#define PIC_REGISTER_ICW4       0x01
#define PIC_REGISTER_IMR        0x01

#define PIC_ICW1_ICW4           0x01
#define PIC_ICW1_SELECT         0x10

/* The two PICs have 8 lines each. The first one has lines 0 to 7. The output of
 * the second one is wired to line 2 of the first (the cascade line), so line 2
 * is no device line. */
#define PIC_LINE_COUNT          16
#define PIC_LINE_CASCADE        2
#define PIC_LINE_SECONDARY      8 // First line of the second PIC

#define PIC_ICW3_SLAVE          PIC_LINE_CASCADE
#define PIC_ICW3_CASCADE        (1 << PIC_LINE_CASCADE)

#define PIC_ICW4_MICROPC        0x01

#define PIC_ELCR_MASK(Irq)      (1 << (Irq))

/**
 * @brief Initializes the two legacy 8259 PIC controllers and probes for an ELCR
 * register.
 *
 * The vector of a PIC line is its interrupt table index
 * (X86InterruptLineToTableIndex). Every device line is masked afterwards. Only
 * line 2 is open, which connects the second PIC to the first.
 */
KERNELAPI void KERNELABI
PicInitialize(void);

/**
 * @brief Masks or unmasks an ISA IRQ line and optionally updates its trigger
 * mode on systems with an ELCR register.
 *
 * @param Irq            ISA IRQ number (0 to 15).
 * @param Enable         1 to unmask, 0 to mask, or -1 to leave unchanged.
 * @param LevelTriggered 1 for level mode, 0 for edge mode, or -1 to leave unchanged.
 */
KERNELAPI void KERNELABI
PicConfigureLine(
    _In_ int Irq,
    _In_ int Enable,
    _In_ int LevelTriggered);

/**
 * @brief Tells whether the PIC has an ELCR register for selecting level mode.
 * Without it every PIC line is edge triggered. Set by PicInitialize.
 *
 * @return 1 if the ELCR is present, 0 otherwise.
 */
KERNELAPI int KERNELABI
PicIsElcrPresent(void);

/**
 * @brief Reads the current mask and trigger configuration for an ISA IRQ line.
 *
 * @param Irq            ISA IRQ number (0 to 15).
 * @param Enabled        Receives 1 if the line is unmasked, 0 if masked.
 * @param LevelTriggered Receives 1 if level triggered, 0 if edge triggered.
 */
KERNELAPI void KERNELABI
PicGetConfiguration(
    _In_  int  Irq,
    _Out_ int* Enabled,
    _Out_ int* LevelTriggered);

/**
 * @brief Signals end of interrupt to the primary (and secondary for IRQ >= 8)
 * 8259 PIC chip.
 *
 * @param Irq ISA IRQ number (0 to 15).
 */
KERNELAPI void KERNELABI
PicSendEoi(
    _In_ int Irq);

#endif //!_X86_PIC_H_
