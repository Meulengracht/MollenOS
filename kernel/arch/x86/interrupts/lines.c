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
 * The line controllers of x86: one for each I/O APIC, or one for the PIC
 * (the two 8259 chips) on a machine without an I/O APIC. Each has a set of the
 * operations in InterruptLineOperations. They are next to each other here,
 * as both need to know whether a line is level or edge triggered, and an ISA
 * line of an I/O APIC also has a trigger bit at the PIC (the ELCR).
 */

//#define __TRACE

#include <arch/x86/arch.h>
#include <debug.h>
#include <interrupts/controller.h>
#include <machine.h>
#include <os/types/interrupt.h>
#include <x86/apic.h>
#include <x86/interrupts.h>
#include <x86/pic.h>

#define APIC_DESTINATION_ALL          0x1
#define APIC_DESTINATION_GROUP(group) (1 << (group))
#define NUM_ISA_INTERRUPTS            16

static inline uuid_t
__GetBspCoreId(void)
{
    if (!GetCurrentDomain() || !GetCurrentDomain()->CoreGroup.Cores) {
        return CpuCoreId(GetMachine()->Processor.Cores);
    }
    return CpuCoreId(GetCurrentDomain()->CoreGroup.Cores);
}

// Tells whether a line is an ISA line of the machine. A line below 16 that has
// a PCI pin is used by a PCI device, and follows the rules of a PCI line.
static inline int
__IsIsaLine(
    _In_ const InterruptControllerResource_t* resource)
{
    return resource->Line < NUM_ISA_INTERRUPTS && resource->Pin == INTERRUPT_NONE;
}

// Decides the trigger and the polarity of a line, for the I/O APIC and for the
// PIC. The result has APIC_LEVEL_TRIGGER set for a level line (else edge) and
// APIC_ACTIVE_LOW set for an active low line (else active high). These are the
// bits of a redirection entry. The rules are:
// 1. Firmware describes the line (INTERRUPT_ACPICONFORM_PRESENT). The trigger
//    and polarity flags are used as they are, for every line.
// 2. Nothing describes the line. An ISA line follows its trigger bit at the PIC
//    (the ELCR): level and active low when the bit is set, else edge and active
//    high. Every other line is level and active low, as PCI lines are.
// 3. A MADT interrupt source override describes the line. It needs no code
//    here, as X86InterruptApplyOverride has put it into AcpiConform when the
//    line was reserved, so rule 1 applies.
// 4. A legacy ACPI descriptor (INTERRUPT_ACPICONFORM_ISA_IRQ) describes the line.
//    X86InterruptApplyOverride has decided whether its trigger and polarity are
//    used, so rule 1 applies here too.
static uint32_t
__GetTriggerFlags(
    _In_ const InterruptControllerResource_t* resource)
{
    uint32_t triggerFlags = 0;
    int      enabled;
    int      levelTriggered;

    if (resource->AcpiConform & INTERRUPT_ACPICONFORM_PRESENT) {
        if (resource->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) {
            triggerFlags |= APIC_LEVEL_TRIGGER;
        }
        if (resource->AcpiConform & INTERRUPT_ACPICONFORM_POLARITY) {
            triggerFlags |= APIC_ACTIVE_LOW;
        }
        return triggerFlags;
    }

    if (__IsIsaLine(resource)) {
        PicGetConfiguration(resource->Line, &enabled, &levelTriggered);
        if (!levelTriggered) {
            return 0;
        }
    }
    return APIC_LEVEL_TRIGGER | APIC_ACTIVE_LOW;
}

// Builds the redirection entry of an I/O APIC pin, without the vector and with
// the mask bit clear. The upper half holds the CPUs that get the interrupt. The
// lower half holds the delivery mode and the trigger and polarity from
// __GetTriggerFlags. An ISA line goes to the boot CPU. Every other line goes to
// all CPUs, and the one with the lowest priority takes the interrupt.
static uint64_t
__GetApicConfiguration(
    _In_ const InterruptControllerResource_t* resource)
{
    UInteger64_t flags;

    TRACE("__GetApicConfiguration(%i:%i, conform 0x%x)",
          resource->Line, resource->Pin, resource->AcpiConform);

    if (__IsIsaLine(resource)) {
        // The destination is the APIC ID of one CPU (physical mode), so the
        // logical bit stays clear.
        flags.u.LowPart  = APIC_DELIVERY_MODE(APIC_MODE_FIXED);
        flags.u.HighPart = APIC_DESTINATION(__GetBspCoreId());
    } else {
        // So we could load balance by splitting it up between group 1-7, but for now all to all
        flags.u.LowPart  = APIC_DESTINATION_LOGICAL | APIC_DELIVERY_MODE(APIC_MODE_LOWEST_PRIORITY);
        flags.u.HighPart = APIC_DESTINATION(APIC_DESTINATION_ALL);
    }

    flags.u.LowPart |= __GetTriggerFlags(resource);
    TRACE("__GetApicConfiguration returns=0x%x:0x%x", flags.u.HighPart, flags.u.LowPart);
    return flags.QuadPart;
}

// Sets an ISA line of an I/O APIC to level triggered at the PIC (the ELCR) when
// its redirection flags say so. In APIC mode the ELCR decides how the line
// reaches the I/O APIC. An edge line keeps its ELCR bit.
static void
__ConfigureIsaTrigger(
    _In_ const InterruptControllerResource_t* resource,
    _In_ uint64_t                             apicFlags)
{
    if (resource->Line < NUM_ISA_INTERRUPTS && (apicFlags & APIC_LEVEL_TRIGGER)) {
        PicConfigureLine(resource->Line, -1, 1);
    }
}

// The controller of an I/O APIC has one line for each pin, from its first GSI
// on, so ControllerLine is the pin. The operations below do not check it again.
// InterruptControllerResolve only finds the controller for a line of its range,
// and GsiBase and PinCount never change after the controller is created.
static oserr_t
__IoApicSetEnabled(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    const X86IoApic_t* ioApic = context;
    int                pin = resource->ControllerLine;
    uint64_t           apicFlags;
    uint64_t           existing;
    uuid_t             tableIndex;

    TRACE("__IoApicSetEnabled(Vector 0x%" PRIxIN ", Enable %i)", resource->TableIndex, enable);
    if (enable == 0) {
        // Set only the mask bit, as Linux's mask_ioapic_irq does. The
        // pin keeps its trigger, so the I/O APIC still follows the
        // state of a level line while it is off. As an edge pin it
        // could keep a request that the device has taken back, or
        // miss one that is raised now. The vector stays too, so the
        // EOI of an interrupt that a CPU still handles finds the pin.
        // A released pin stays like this. It delivers nothing while
        // it is masked, and the next enable writes the whole entry.
        ApicMaskIoEntry(ioApic->Registers, pin);
        return OS_EOK;
    }

    tableIndex = (resource->TableIndex & 0xFF);
    apicFlags  = __GetApicConfiguration(resource);
    apicFlags  |= tableIndex;
    TRACE("Calculated flags for interrupt: 0x%" PRIxIN " (TableIndex %" PRIuIN ")", LODWORD(apicFlags), tableIndex);
    __ConfigureIsaTrigger(resource, apicFlags);

    // Installs the whole entry only when the pin is masked now or has an
    // SMI entry, in one locked step with the read. Nothing of an earlier
    // reservation of the pin stays.
    existing = ApicInstallIoEntry(ioApic->Registers, pin, apicFlags);

    // The setup leaves an SMI entry of the firmware alone, masked or not. The
    // driver that asks for the line gets the pin, as on Linux
    // (mp_irqdomain_alloc builds a new entry).
    if (ApicIsSmiEntry(existing)) {
        WARNING("I/O APIC %u: pin %d (line %d) had the SMI entry 0x%016llx of the firmware, "
                "the entry of the driver replaces it",
                ioApic->Id, pin, resource->Line, (unsigned long long)existing);
        return OS_EOK;
    }

    // A pin that was on already keeps its entry. It must have the same vector,
    // or its interrupts reach the handlers of another table slot.
    if (!(existing & APIC_MASKED)) {
        if (LOBYTE(LOWORD(LODWORD(existing))) != tableIndex) {
            FATAL(FATAL_SCOPE_KERNEL, "Table index for already installed interrupt: %" PRIuIN "",
                  tableIndex);
        }
    } else {
        TRACE("Installed line %i => 0x%" PRIxIN "", resource->Line, LODWORD(apicFlags));
    }
    return OS_EOK;
}

static oserr_t
__IoApicCheckOneShot(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    (void)context;

    // The line is masked in its redirection entry. The trigger is the one
    // __IoApicSetEnabled writes there. An edge that arrives while the pin is
    // masked is lost on the I/O APIC, so edges are refused (O7).
    if (!(__GetTriggerFlags(resource) & APIC_LEVEL_TRIGGER)) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static void
__IoApicMask(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    const X86IoApic_t* ioApic = context;

    ApicMaskIoEntry(ioApic->Registers, resource->ControllerLine);
}

static void
__IoApicUnmask(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    const X86IoApic_t* ioApic = context;

    ApicUnmaskIoEntry(ioApic->Registers, resource->ControllerLine);
}

// Resolve and Release stay NULL here and for the PIC. The architecture gives the
// table slot, firmware names a line by its system line (the GSI), and nothing is
// kept for a reservation.
static const struct InterruptLineOperations g_ioApicOperations = {
    .SetEnabled   = __IoApicSetEnabled,
    .CheckOneShot = __IoApicCheckOneShot,
    .Mask         = __IoApicMask,
    .Unmask       = __IoApicUnmask
};

// Tells whether the PIC can serve a line with the trigger flags that
// __GetTriggerFlags gave for it. The PIC has edge with active high, and with an
// ELCR also level with active low. The cascade line belongs to the second PIC.
static oserr_t
__PicCheckLine(
    _In_ const InterruptControllerResource_t* resource,
    _In_ uint32_t                             triggerFlags)
{
    if (resource->Line == PIC_LINE_CASCADE) {
        WARNING("__PicCheckLine: line %d connects the second PIC and can't be a device line", resource->Line);
        return OS_ENOTSUPPORTED;
    }

    if (triggerFlags == 0 ||
        (triggerFlags == (APIC_LEVEL_TRIGGER | APIC_ACTIVE_LOW) && PicIsElcrPresent())) {
        return OS_EOK;
    }

    WARNING("__PicCheckLine: line %d is %s, %s, which the PIC can't do (ELCR present %d)",
            resource->Line,
            (triggerFlags & APIC_LEVEL_TRIGGER) ? "level" : "edge",
            (triggerFlags & APIC_ACTIVE_LOW) ? "active low" : "active high",
            PicIsElcrPresent());
    return OS_ENOTSUPPORTED;
}

static oserr_t
__PicSetEnabled(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    uint32_t triggerFlags;
    oserr_t  status;

    (void)context;
    TRACE("__PicSetEnabled(line %i, enable %i)", resource->Line, enable);

    if (enable == 0) {
        // The enable refuses the cascade line, so there is nothing to undo.
        // Masking it would stop every line of the second PIC.
        if (resource->Line != PIC_LINE_CASCADE) {
            PicConfigureLine(resource->Line, 0, -1);
        }
        return OS_EOK;
    }

    triggerFlags = __GetTriggerFlags(resource);
    status = __PicCheckLine(resource, triggerFlags);
    if (status != OS_EOK) {
        return status;
    }

    // Write the ELCR bit both ways. Firmware may have left it set for a line that
    // is edge triggered now. A line that nothing describes has its trigger from
    // the ELCR, so its bit stays as it is.
    PicConfigureLine(resource->Line, 1, (triggerFlags & APIC_LEVEL_TRIGGER) ? 1 : 0);
    return OS_EOK;
}

static oserr_t
__PicCheckOneShot(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    uint32_t triggerFlags = __GetTriggerFlags(resource);
    oserr_t  status;

    (void)context;
    status = __PicCheckLine(resource, triggerFlags);
    if (status != OS_EOK) {
        return status;
    }

    // The line is masked in the IMR. Only a line in level mode can be held.
    if (!(triggerFlags & APIC_LEVEL_TRIGGER)) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static void
__PicMask(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    (void)context;
    PicConfigureLine(resource->Line, 0, -1);
}

static void
__PicUnmask(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    (void)context;
    PicConfigureLine(resource->Line, 1, -1);
}

static const struct InterruptLineOperations g_picOperations = {
    .SetEnabled   = __PicSetEnabled,
    .CheckOneShot = __PicCheckOneShot,
    .Mask         = __PicMask,
    .Unmask       = __PicUnmask
};

// Firmware never names the PIC, so it gets the ID that more than one controller
// can have.
#define __PIC_CONTROLLER_ID 0

void
X86InterruptCreateLineControllers(void)
{
    X86IoApic_t* ioApic = ApicGetNextIoApic(NULL);
    oserr_t      status;

    // The PIC only takes the lines when firmware lists no I/O APIC. An I/O APIC
    // that could not be set up does not bring the PIC back.
    if (ioApic == NULL) {
        status = InterruptControllerCreate(
            __PIC_CONTROLLER_ID,
            0,
            NUM_ISA_INTERRUPTS,
            &g_picOperations,
            NULL
        );
        if (status != OS_EOK) {
            ERROR("X86InterruptCreateLineControllers: PIC controller %u (first line 0, %d lines) failed: %u. "
                  "Its lines can't be used",
                  __PIC_CONTROLLER_ID, NUM_ISA_INTERRUPTS, status);
        }
        return;
    }

    for (; ioApic != NULL; ioApic = ApicGetNextIoApic(ioApic)) {
        // ApicInitialize has logged why the registers of this one are missing.
        if (ioApic->Registers == 0) {
            continue;
        }

        status = InterruptControllerCreate(
            ioApic->Id,
            ioApic->GsiBase,
            ioApic->PinCount,
            &g_ioApicOperations,
            ioApic
        );
        if (status != OS_EOK) {
            ERROR("X86InterruptCreateLineControllers: I/O APIC %u at 0x%llx (first line %d, %d lines) failed: %u. "
                  "Its lines can't be used",
                  ioApic->Id, (unsigned long long)ioApic->PhysicalAddress, ioApic->GsiBase, ioApic->PinCount, status);
        }
    }
}
