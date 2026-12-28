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
 * ArchInterruptResolveGsiv and MADT interrupt source overrides for x86:
 * how an ACPI interrupt (a GSIV and the trigger and polarity of its
 * descriptor) becomes an I/O APIC line (docs/acpi-device-bus-design.md, D18).
 *
 * On x86 a GSIV is an ISA IRQ (0 to 15) or a GSI (Global System Interrupt,
 * an I/O APIC pin counted from the first I/O APIC). An ISA IRQ is the GSI
 * with the same number, unless the MADT holds an interrupt source override
 * for it. The override names the GSI the IRQ is wired to and its trigger and
 * polarity (ACPI 6.5, 5.2.12.5). RegisterInterruptOverride stores those
 * overrides here during boot.
 *
 * The table is used at two points. ArchInterruptResolveGsiv answers a question of
 * the device manager: which line an interrupt is, and which flags the line will
 * have. It changes nothing. ArchInterruptTranslateLine reserves the line, and gets
 * the same two values from X86InterruptApplyOverride. Both use __RouteLine, so they
 * always give the same line and flags. No override is used on a machine without an
 * I/O APIC (PIC mode).
 *
 * An ACPI device names its interrupt with one of two descriptors. Interrupt() can
 * name any GSI, and its trigger and polarity are used as they are. The older IRQ()
 * and IRQNoFlags(), called legacy descriptors, can only name an ISA IRQ. Some
 * firmware gives them a wrong trigger or polarity. __RouteLine therefore uses the
 * ISA default instead when the MADT has no override for the IRQ
 * (__GetFlagsWithoutOverride).
 *
 * The device manager and the driver reserve the line with the flags of the resolve,
 * so the rules run on them a second time. That must give the same flags again.
 */

#include <arch/interrupts.h>
#include <x86/apic.h>
#include <x86/cpu.h>
#include <x86/interrupts.h>
#include <assert.h>
#include <debug.h>
#ifdef __OSCONFIG_ACPI_SUPPORT
#include <firmware/acpi/tables.h>
#endif
#include <heap.h>
#include <limits.h>

// Maps from a source IRQ to its routed GSI line and ACPI conform flags.
struct __X86InterruptOverride {
    unsigned int OverrideFlags;
    int          SourceLine;
    int          DestinationLine;
};

static struct __X86InterruptOverride* g_interruptOverrides = NULL;
static int                            g_interruptOverrideCount = 0;

// The trigger and the polarity of a line. An override decides both. Fixed and
// shared stay as the descriptor gives them.
#define __TRIGGER_FLAGS (INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY)

// ISA IRQs are 0 to 15. The PS/2 controller has IRQ 1 for the keyboard and IRQ 12
// for the mouse.
#define __ISA_IRQ_COUNT    16U
#define __ISA_IRQ_KEYBOARD 1
#define __ISA_IRQ_MOUSE    12

oserr_t
CreateInterruptOverrides(
    _In_ int numberOfInterruptOverrides)
{
    int i;

    TRACE("CreateInterruptOverrides(count=%d)", numberOfInterruptOverrides);
    assert(g_interruptOverrides == NULL);
    assert(numberOfInterruptOverrides > 0);

    g_interruptOverrides = (struct __X86InterruptOverride*)kmalloc(
        sizeof(struct __X86InterruptOverride) * numberOfInterruptOverrides);
    if (g_interruptOverrides == NULL) {
        ERROR("CreateInterruptOverrides: allocation failed for %d entries", numberOfInterruptOverrides);
        return OS_EOOM;
    }
    g_interruptOverrideCount = numberOfInterruptOverrides;

    for (i = 0; i < g_interruptOverrideCount; i++) {
        g_interruptOverrides[i].SourceLine = -1;
    }
    return OS_EOK;
}

oserr_t
RegisterInterruptOverride(
    _In_ int          sourceInterruptLine,
    _In_ int          destinationInterruptLine,
    _In_ unsigned int interruptFlags)
{
#ifdef __OSCONFIG_ACPI_SUPPORT
    int i;

    TRACE("RegisterInterruptOverride(source=%d, destination=%d, flags=0x%x)",
          sourceInterruptLine, destinationInterruptLine, interruptFlags);
    assert(g_interruptOverrideCount > 0);

    for (i = 0; i < g_interruptOverrideCount; i++) {
        if (g_interruptOverrides[i].SourceLine == -1) {
            g_interruptOverrides[i].SourceLine = sourceInterruptLine;
            g_interruptOverrides[i].DestinationLine = destinationInterruptLine;
            g_interruptOverrides[i].OverrideFlags =
                ConvertAcpiFlagsToConformFlags(interruptFlags, destinationInterruptLine);
            return OS_EOK;
        }
    }
    ERROR("RegisterInterruptOverride: no free entry for source %d, destination %d",
          sourceInterruptLine, destinationInterruptLine);
    return OS_EUNKNOWN;
#else
    TRACE("RegisterInterruptOverride: ACPI overrides are not supported");
    (void)sourceInterruptLine;
    (void)destinationInterruptLine;
    (void)interruptFlags;
    return OS_ENOTSUPPORTED;
#endif
}

// Finds the override of a source line. Returns NULL when the line has none.
// Unused entries have SourceLine -1, which no device line matches.
// In PIC mode no line has one. An override names a pin of an I/O APIC, and that
// machine has none. IRQ 0 with its usual override to GSI 2 stays on line 0 of the
// PIC then.
static const struct __X86InterruptOverride*
__FindOverride(
    _In_ int sourceLine)
{
    if (GetApicInterruptMode() == InterruptMode_PIC) {
        return NULL;
    }

    for (int i = 0; i < g_interruptOverrideCount; i++) {
        if (g_interruptOverrides[i].SourceLine == sourceLine) {
            return &g_interruptOverrides[i];
        }
    }
    return NULL;
}

// Names the trigger and polarity of a line for the log.
static const char*
__GetTriggerName(
    _In_ unsigned int acpiConform)
{
    if (acpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) {
        return (acpiConform & INTERRUPT_ACPICONFORM_POLARITY) ? "level, active low" : "level, active high";
    }
    return (acpiConform & INTERRUPT_ACPICONFORM_POLARITY) ? "edge, active low" : "edge, active high";
}

// Gives the flags of a line that has no override. Only a legacy descriptor
// (INTERRUPT_ACPICONFORM_ISA_IRQ) can lose its trigger and polarity here. Its line
// becomes edge triggered, active high, the default of the ISA bus. Linux has the same
// rule (acpi_dev_get_irqresource). There are two exceptions:
// - PIC mode uses the descriptor. The MADT rules are for the pins of an I/O APIC.
// - The PS/2 lines keep the descriptor on an AMD Zen CPU. The ISA default breaks the
//   PS/2 keyboard of machines with a Ryzen 6000 or newer.
// Linux also has two lists of boards with a rule of their own for IRQ 1. They are left
// out, as Vali does not read the board names, which are in the DMI tables.
//
// The ISA_IRQ flag stays set. Nothing looks at it after the line is reserved.
static unsigned int
__GetFlagsWithoutOverride(
    _In_ int          line,
    _In_ unsigned int acpiConform)
{
    if (!(acpiConform & INTERRUPT_ACPICONFORM_ISA_IRQ)) {
        return acpiConform;
    }

    if (GetApicInterruptMode() == InterruptMode_PIC) {
        return acpiConform;
    }

    if ((line == __ISA_IRQ_KEYBOARD || line == __ISA_IRQ_MOUSE) && CpuIsAmdZen()) {
        return acpiConform;
    }
    return acpiConform & ~__TRIGGER_FLAGS;
}

// Decides which line a source line ends on and which flags the kernel uses for it.
// This is the only place with that rule, for a resolve and for a reservation. It logs
// nothing, as a resolve changes nothing. Returns the override that was used, or NULL.
static const struct __X86InterruptOverride*
__RouteLine(
    _In_  int           sourceLine,
    _In_  unsigned int  acpiConform,
    _Out_ int*          lineOut,
    _Out_ unsigned int* acpiConformOut)
{
    const struct __X86InterruptOverride* entry;

    entry = __FindOverride(sourceLine);
    if (entry == NULL) {
        *lineOut = sourceLine;
        *acpiConformOut = __GetFlagsWithoutOverride(sourceLine, acpiConform);
        return NULL;
    }
    *lineOut = entry->DestinationLine;
    *acpiConformOut = (acpiConform & ~__TRIGGER_FLAGS) | (entry->OverrideFlags & __TRIGGER_FLAGS);

    // Firmware describes the line with the override. The caller may have had no
    // description, for example the PIT on IRQ 0. Without this flag such a line
    // would keep its default trigger and polarity (__GetTriggerFlags in lines.c).
    *acpiConformOut |= INTERRUPT_ACPICONFORM_PRESENT;
    return entry;
}

void
X86InterruptApplyOverride(
    _InOut_ int*          lineInOut,
    _InOut_ unsigned int* acpiConformInOut)
{
    const struct __X86InterruptOverride* entry;
    int                                  sourceLine = *lineInOut;
    unsigned int                         acpiConform = *acpiConformInOut;

    entry = __RouteLine(sourceLine, acpiConform, lineInOut, acpiConformInOut);

    // Without an override only the rule for legacy descriptors changes the flags. A
    // caller that has the flags of a resolve gets no warning, as they do not change.
    // deviced is one, and logs the change itself (__WarnReplacedTrigger in its
    // bus/acpi/interrupts.c).
    if (entry == NULL && *acpiConformInOut != acpiConform) {
        WARNING("X86InterruptApplyOverride: the ACPI descriptor of IRQ %d says %s, but %s is used",
                sourceLine, __GetTriggerName(acpiConform), __GetTriggerName(*acpiConformInOut));
    }
}

oserr_t
ArchInterruptResolveGsiv(
    _In_  uint32_t      gsiv,
    _In_  unsigned int  acpiFlags,
    _Out_ int*          lineOut,
    _Out_ unsigned int* acpiFlagsOut)
{
    unsigned int triggerFlags = acpiFlags & __TRIGGER_FLAGS;

    // Lines are int in the kernel. The caller checks that a controller owns
    // the line.
    if (gsiv > INT_MAX) {
        WARNING("ArchInterruptResolveGsiv: GSIV %u is out of range", gsiv);
        return OS_EINVALPARAMS;
    }

    // A legacy descriptor has one bit for each of the 16 ISA IRQs, so it can't
    // name a higher number.
    if ((acpiFlags & INTERRUPT_ACPICONFORM_ISA_IRQ) && gsiv >= __ISA_IRQ_COUNT) {
        WARNING("ArchInterruptResolveGsiv: GSIV %u with flags 0x%x is marked as an ISA IRQ, but these end at %u",
                gsiv, acpiFlags, __ISA_IRQ_COUNT - 1);
        return OS_EINVALPARAMS;
    }

    // An I/O APIC pin takes every trigger and polarity. The PIC only has edge
    // with active high (neither flag), and level with active low (both flags).
    // These are the flags of the descriptor, which PIC mode always uses.
    if (GetApicInterruptMode() == InterruptMode_PIC && triggerFlags != 0 && triggerFlags != __TRIGGER_FLAGS) {
        WARNING("ArchInterruptResolveGsiv: GSIV %u with flags 0x%x is %s, which the PIC can't do",
                gsiv, acpiFlags,
                (acpiFlags & INTERRUPT_ACPICONFORM_TRIGGERMODE) ? "level, active high" : "edge, active low");
        return OS_ENOTSUPPORTED;
    }

    // The line and the flags that a reservation of this GSIV gets.
    (void)__RouteLine((int)gsiv, acpiFlags, lineOut, acpiFlagsOut);
    TRACE("ArchInterruptResolveGsiv: GSIV %u with flags 0x%x is line %d with flags 0x%x",
          gsiv, acpiFlags, *lineOut, *acpiFlagsOut);
    return OS_EOK;
}
