/* MollenOS
 *
 * Copyright 2011 - 2017, Philip Meulengracht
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
 * x86 PIC (Programmable Interrupt Controller), the two 8259 chips. Used on both
 * i386 and amd64.
 */

#include <arch/io.h>
#include <arch/x86/arch.h>
#include <x86/pic.h>
#include <x86/interrupt_lock.h>

// The vector of the first line of each PIC. A PIC adds the number of its line to
// it. The vector of a line must be its interrupt table index, which is
// INTERRUPT_PHYSICAL_BASE plus the line (X86InterruptLineToTableIndex).
#define __PIC_PRIMARY_VECTOR_BASE   INTERRUPT_PHYSICAL_BASE
#define __PIC_SECONDARY_VECTOR_BASE (INTERRUPT_PHYSICAL_BASE + PIC_LINE_SECONDARY)

// A PIC replaces the lowest three bits of its vector base with the line number.
_Static_assert((__PIC_PRIMARY_VECTOR_BASE & 7) == 0, "The vector base of a PIC must be a multiple of 8");
_Static_assert((__PIC_SECONDARY_VECTOR_BASE & 7) == 0, "The vector base of a PIC must be a multiple of 8");

static int g_elcrInitialized = 0;

// Retrieves the ELCR status register(s). Caller holds X86InterruptLock when
// reading concurrently with line updates.
static oserr_t
__PicGetElcr(
    _Out_ uint16_t* Elcr)
{
    uint16_t Status = 0;
    size_t   Storage = 0;

    if (ReadDirectIo(DeviceIoPortBased, PIC_PORT_ELCR + 1, 1, &Storage) != OS_EOK) {
        return OS_EUNKNOWN;
    }
    Status = (Storage & 0xFF) << 8;
    if (ReadDirectIo(DeviceIoPortBased, PIC_PORT_ELCR, 1, &Storage) != OS_EOK) {
        return OS_EUNKNOWN;
    }
    Status |= (Storage & 0xFF);

    *Elcr = Status;
    return OS_EOK;
}

void
PicInitialize(void)
{
    uint16_t Status = 0;
    size_t   Storage = 0;

    // Initialize controller 1
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY + PIC_REGISTER_ICW1, 1,    PIC_ICW1_SELECT | PIC_ICW1_ICW4);
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY + PIC_REGISTER_ICW2, 1,    __PIC_PRIMARY_VECTOR_BASE);
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY + PIC_REGISTER_ICW3, 1,    PIC_ICW3_CASCADE);
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY + PIC_REGISTER_ICW4, 1,    PIC_ICW4_MICROPC);

    // Initialize controller 2
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY + PIC_REGISTER_ICW1, 1,  PIC_ICW1_SELECT | PIC_ICW1_ICW4);
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY + PIC_REGISTER_ICW2, 1,  __PIC_SECONDARY_VECTOR_BASE);
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY + PIC_REGISTER_ICW3, 1,  PIC_ICW3_SLAVE);
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY + PIC_REGISTER_ICW4, 1,  PIC_ICW4_MICROPC);

    // Mask every device line. The cascade line of the first PIC stays open, as
    // nothing else would open it when a line of the second PIC is enabled. The
    // second PIC is fully masked, so nothing arrives through it until then. This
    // also holds in APIC mode, where no line of the PIC is ever enabled.
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY + PIC_REGISTER_IMR,   1, 0xFF & ~(1 << PIC_LINE_CASCADE));
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY + PIC_REGISTER_IMR, 1, 0xFF);

    // Send initial non-specific EOIs.
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY,   1, 0x20);
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY, 1, 0x20);
    
    // Clear any in-service interrupts left by firmware.
    ReadDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY, 1, &Storage);
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY, 1, 0x08 | 0x03);
    ReadDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY, 1, &Storage);
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY, 1, 0x08 | 0x03);
    
    // Detect ELCR presence by verifying that IRQs 0, 1, 2, 8 and 13 are edge
    // triggered (bit clear).
    if (__PicGetElcr(&Status) == OS_EOK &&
        (Status & (PIC_ELCR_MASK(0) | PIC_ELCR_MASK(1) | PIC_ELCR_MASK(2) |
        PIC_ELCR_MASK(8) | PIC_ELCR_MASK(13))) == 0) {
        g_elcrInitialized = 1;
    } else {
        g_elcrInitialized = 0;
    }
}

int
PicIsElcrPresent(void)
{
    return g_elcrInitialized;
}

void
PicConfigureLine(
    _In_ int Irq,
    _In_ int Enable,
    _In_ int LevelTriggered)
{
    uint16_t Status = 0;
    size_t   Mask = 0;

    // The read, modify, and write of the ELCR and IMR run under the shared
    // controller lock, because one-shot dispatch masks lines from interrupt
    // context on any CPU.
    X86InterruptLock();

    if (g_elcrInitialized == 1 && LevelTriggered != -1) {
        if (__PicGetElcr(&Status) == OS_EOK) {
            if (LevelTriggered == 1) {
                Status |= PIC_ELCR_MASK(Irq);
            } else {
                Status &= ~(PIC_ELCR_MASK(Irq));
            }
            if (Irq >= 8) {
                WriteDirectIo(DeviceIoPortBased, PIC_PORT_ELCR + 1, 1, Status >> 8);
            } else {
                WriteDirectIo(DeviceIoPortBased, PIC_PORT_ELCR, 1, Status & 0xff);
            }
        }
    }

    if (Enable != -1) {
        if (Enable == 0) {
            if (Irq >= 8) {
                ReadDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY + PIC_REGISTER_IMR, 1, &Mask);
                WriteDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY + PIC_REGISTER_IMR, 1, Mask | (1 << (Irq - 8)));
            } else {
                ReadDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY + PIC_REGISTER_IMR, 1, &Mask);
                WriteDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY + PIC_REGISTER_IMR, 1, Mask | (1 << Irq));
            }
        } else {
            if (Irq >= 8) {
                ReadDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY + PIC_REGISTER_IMR, 1, &Mask);
                WriteDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY + PIC_REGISTER_IMR, 1, Mask & ~(1 << (Irq - 8)));
            } else {
                ReadDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY + PIC_REGISTER_IMR, 1, &Mask);
                WriteDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY + PIC_REGISTER_IMR, 1, Mask & ~(1 << Irq));
            }
        }
    }

    X86InterruptUnlock();
}

void
PicGetConfiguration(
    _In_  int  Irq,
    _Out_ int* Enabled,
    _Out_ int* LevelTriggered)
{
    uint16_t Status = 0;
    size_t   Mask = 0;

    *Enabled = 0;
    *LevelTriggered = 0;

    X86InterruptLock();

    if (g_elcrInitialized == 1 && __PicGetElcr(&Status) == OS_EOK) {
        if (Status & PIC_ELCR_MASK(Irq)) {
            *LevelTriggered = 1;
        }
    }

    if (Irq >= 8) {
        ReadDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY + PIC_REGISTER_IMR, 1, &Mask);
        Irq -= 8;
    } else {
        ReadDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY + PIC_REGISTER_IMR, 1, &Mask);
    }

    X86InterruptUnlock();
    *Enabled = (Mask & (1 << Irq)) == 0 ? 1 : 0;
}

void
PicSendEoi(
    _In_ int Irq)
{
    if (Irq >= 8) {
        WriteDirectIo(DeviceIoPortBased, PIC_PORT_SECONDARY, 1, 0x20);
    }
    WriteDirectIo(DeviceIoPortBased, PIC_PORT_PRIMARY, 1, 0x20);
}
