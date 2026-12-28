/**
 * Copyright, Philip Meulengracht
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
 */

#ifndef __VALI_INTERRUPT_TYPES_H__
#define __VALI_INTERRUPT_TYPES_H__

#include <os/types/interrupt.h>

// Interrupt IDs are (generation << 16) | table index. Interrupt group handles
// are (generation << 16) | INTERRUPT_GROUP_TAG. Table indexes stay below the
// tag (MAX_SUPPORTED_INTERRUPTS <= INTERRUPT_GROUP_TAG), so a group handle can
// never be taken for an interrupt ID, or the other way round.
#define INTERRUPT_GROUP_TAG 0xFFFFU

#define INTERRUPT_KERNEL 0x10000000U

typedef struct InterruptMessage {
    uint64_t Address;
    uint32_t Data;
} InterruptMessage_t;

typedef struct InterruptDescriptor {
    // Kernel handlers receive Context directly. For user handlers,
    // InterruptBind maps the resources in ResourceTable into their process.
    InterruptResourceTable_t ResourceTable;
    void*                    Context;

    // The platform may replace Line with the line number used by the hardware.
    // For a software interrupt (INTERRUPT_SOFT) Line is a table index, or
    // INTERRUPT_NONE to get any free one.
    unsigned int AcpiConform;
    int          Line;
    int          Pin;

    // Candidate lines (INTERRUPT_VECTOR) for kernel devices such as HPET. The
    // kernel picks one and writes it to Line. INTERRUPT_NONE ends the list.
    int Vectors[INTERRUPT_MAXVECTORS];

    // Standalone MSI callers receive the same encoding as message groups.
    uint64_t  MsiAddress;
    uintptr_t MsiValue;
} InterruptDescriptor_t;

// Routing and controller state for one reserved interrupt source.
typedef struct InterruptControllerResource {
    // Line or message controller responsible for this source. NULL for a
    // software interrupt (INTERRUPT_SOFT), which only CPUs raise. It has no
    // hardware to enable, mask or release, and it can be reserved before any
    // controller exists.
    struct SystemInterruptController* Controller;
    // A number that a message controller stores for its own calls. The interrupt
    // core never reads it. The MSI block of the Raspberry Pi 4 stores the ordinal
    // of the message, and the GICv3 ITS the EventID, which is the same number. The
    // MIP of the Raspberry Pi 5 stores the number that the device writes. Line
    // controllers and the message controller of x86 leave it at 0.
    uintptr_t                         Token;
    // Index in the kernel's sparse interrupt dispatch table.
    uuid_t                            TableIndex;
    // INTERRUPT_* reservation flags copied when the source was reserved.
    unsigned int                      Flags;
    // Trigger, polarity, and sharing flags (INTERRUPT_ACPICONFORM_*).
    unsigned int                      AcpiConform;
    // System interrupt line number, or INTERRUPT_NONE for pure message vectors.
    // For a line this is the result of ArchInterruptTranslateLine, so on x86 a
    // MADT interrupt source override has been applied to it already. For a
    // software interrupt this is its table index.
    int                               Line;
    // The same line counted from the first line of its controller, such as the
    // pin of an I/O APIC. INTERRUPT_NONE for a message or a software interrupt.
    int                               ControllerLine;
    // PCI INTx pin offset when routed through a PCI interrupt link, or INTERRUPT_NONE.
    int                               Pin;
    // Target doorbell address and data value written by a message interrupt.
    InterruptMessage_t                Message;
} InterruptControllerResource_t;

#endif //!__VALI_INTERRUPT_TYPES_H__
