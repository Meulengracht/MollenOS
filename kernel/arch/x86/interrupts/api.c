/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 *
 * Interrupt Interface
 * - Contains the shared kernel interrupt interface
 *   that all sub-layers must conform to
 *
 * - ISA Interrupts should be routed to boot-processor without lowest-prio?
 */

//#define __TRACE

#include <arch/interrupts.h>
#include <interrupts/interrupts.h>
#include <arch/utils.h>
#include <arch/x86/arch.h>
#include <arch/x86/apic.h>
#include <arch/x86/pic.h>
#include <assert.h>
#include <os/types/interrupt.h>
#include <os/types/register.h>
#include <debug.h>
#include <machine.h>

#define EFLAGS_INTERRUPT_FLAG         (1 << 9)
#define APIC_DESTINATION_ALL          0x1
#define APIC_DESTINATION_GROUP(group) (1 << (group))
#define NUM_ISA_INTERRUPTS            16

extern void  __cli(void);
extern void  __sti(void);
extern reg_t __getflags(void);

uint32_t
InterruptMessageVectorCount(void)
{
    // Ensure that MSI can be used only when the APIC is initialized and the system supports it
    if (ApicIsInitialized() != OS_EOK || GetApicInterruptMode() == InterruptMode_PIC ||
        GetMachine()->Processor.Cores == NULL ||
        CpuCoreId(GetMachine()->Processor.Cores) >= 255) {
        return 0;
    }

    return INTERRUPT_SOFTWARE_END - INTERRUPT_SOFTWARE_BASE;
}

oserr_t
InterruptMessageVector(
    _In_ uint32_t               ordinal,
    _In_ InterruptDescriptor_t* descriptor,
    _In_ InterruptMessage_t*    message)
{
    uint32_t count = InterruptMessageVectorCount();
    uint32_t vector;

    if (descriptor == NULL || message == NULL) {
        return OS_EINVALPARAMS;
    }
    
    if (count == 0) {
        return OS_ENOTSUPPORTED;
    }

    if (ordinal >= count) {
        return OS_EINVALPARAMS;
    }

    vector = INTERRUPT_SOFTWARE_BASE + ordinal;
    descriptor->Line = (int)vector;
    descriptor->Pin = INTERRUPT_NONE;

    // Physical destination, fixed delivery, edge triggered. Route to the BSP
    // until affinity and CPU hotplug can update both routing and PCI messages.

    // MSI Message Address Register (0xFEE00000 LAPIC)
    // Bits 31-20: Must be 0xFEE
    // Bits 19-12: Destination ID
    // Bits 11-04: Reserved
    // Bit      3: 0 = Destination is ONE CPU, 1 = Destination is Group
    // Bit      2: Destination Mode (1 Logical, 0 Physical)
    // Bits 00-01: X
    message->Address = 0xFEE00000ULL | ((uint64_t)CpuCoreId(GetMachine()->Processor.Cores) << 12U);

    // Message Data Register Format
    // Bits 31-16: Reserved
    // Bit     15: Trigger Mode (1 Level, 0 Edge)
    // Bit     14: If edge, this is not used, if level, 1 = Assert, 0 = Deassert
    // Bits 13-11: Reserved
    // Bits 10-08: Delivery Mode, standard
    // Bits 07-00: Vector
    message->Data = vector;
    return OS_EOK;
}

oserr_t
ArchInterruptCreatePciMessageController(
    _In_  uint32_t segment,
    _In_  uint16_t requesterId,
    _Out_ uuid_t*  idOut)
{
    // Every PCI function on x86 shares the platform's message controller,
    // whose vectors any function can use.
    (void)idOut;
    TRACE("ArchInterruptCreatePciMessageController: %u:%04x uses the platform controller on x86",
          segment, requesterId);
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchInterruptGetPciDoorbellPage(
    _In_  uint32_t  segment,
    _In_  uint16_t  requesterId,
    _Out_ uint64_t* doorbellPageOut)
{
    // On x86 every function uses the platform controller, which the kernel
    // does not map into DMA domains.
    (void)doorbellPageOut;
    TRACE("ArchInterruptGetPciDoorbellPage: %u:%04x has no doorbell to map on x86", segment, requesterId);
    return OS_ENOTSUPPORTED;
}

static inline uuid_t
__GetBspCoreId(void)
{
    if (!GetCurrentDomain() || !GetCurrentDomain()->CoreGroup.Cores) {
        return CpuCoreId(GetMachine()->Processor.Cores);
    }
    return CpuCoreId(GetCurrentDomain()->CoreGroup.Cores);
}

static uint64_t
__GetApicConfiguration(
    _In_ const InterruptControllerResource_t* resource)
{
    UInteger64_t flags;

    TRACE("__GetApicConfiguration(%i:%i)",
          resource->Line, resource->Pin);

    // So we could load balance by splitting it up between group 1-7, but for now all to all
    flags.u.LowPart  = APIC_DESTINATION_LOGICAL;
    flags.u.HighPart = APIC_DESTINATION(APIC_DESTINATION_ALL);

    // Case 1 - ISA Interrupts 
    // - In most cases are Edge-Triggered, Active-High
    // - ALL ISA interrupts are going directly to the BSP core
    if (resource->Line < NUM_ISA_INTERRUPTS && resource->Pin == INTERRUPT_NONE) {
        int Enabled, LevelTriggered;
        uuid_t bspCoreId;

        PicGetConfiguration(resource->Line, &Enabled, &LevelTriggered);
        bspCoreId        = __GetBspCoreId();

        // Physical destination, BSP core
        flags.u.LowPart  &= ~(APIC_DESTINATION_LOGICAL);
        flags.u.LowPart  |= APIC_DELIVERY_MODE(APIC_MODE_FIXED);
        flags.u.HighPart = APIC_DESTINATION(bspCoreId); // overwrite
        
        // Configure as level triggered if requested by interrupt flags
        // Ignore polarity mode as that is automatically treated as active low
        // when trigger is set to level
        if (resource->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) {
            LevelTriggered = 1;
        }

        if (LevelTriggered == 1) {
            TRACE("__GetApicConfiguration isa peripheral interrupt (active-low, level-triggered)");
            flags.u.LowPart |= APIC_ACTIVE_LOW;           // Set Polarity
            flags.u.LowPart |= APIC_LEVEL_TRIGGER;        // Set Trigger Mode
        }
        else {
            TRACE("__GetApicConfiguration isa interrupt (active-high, edge-triggered)");
        }
    }
    
    // Case 2 - PCI Interrupts (No-Pin) 
    // - Must be Level Triggered Low-Active
    // - PCI interrupts go to all cores
    else if (resource->Line >= NUM_ISA_INTERRUPTS && resource->Pin == INTERRUPT_NONE) {
        TRACE("__GetApicConfiguration pci interrupt (active-low, level-triggered)");
        flags.u.LowPart |= APIC_DELIVERY_MODE(APIC_MODE_LOWEST_PRIORITY);
        flags.u.LowPart |= APIC_ACTIVE_LOW;
        flags.u.LowPart |= APIC_LEVEL_TRIGGER;
    }

    // Case 3 - PCI Interrupts (Pin) 
    // - Usually Level Triggered Low-Active
    else if (resource->Pin != INTERRUPT_NONE) {
        // If no routing exists use the pci interrupt line
        if (!(resource->AcpiConform & INTERRUPT_ACPICONFORM_PRESENT)) {
            TRACE("__GetApicConfiguration pci interrupt (active-low, level-triggered)");
            flags.u.LowPart |= APIC_DELIVERY_MODE(APIC_MODE_LOWEST_PRIORITY);
            flags.u.LowPart |= APIC_ACTIVE_LOW;
            flags.u.LowPart |= APIC_LEVEL_TRIGGER;
        }
        else {
            TRACE("__GetApicConfiguration pci interrupt (pin-configured - 0x%" PRIxIN ")", resource->AcpiConform);
            flags.u.LowPart |= APIC_DELIVERY_MODE(APIC_MODE_LOWEST_PRIORITY);

            // Both trigger and polarity is either fixed or set by the
            // information we extracted earlier
            if (resource->Line >= NUM_ISA_INTERRUPTS) {
                flags.u.LowPart |= APIC_ACTIVE_LOW;
                flags.u.LowPart |= APIC_LEVEL_TRIGGER;
            }
            else {
                if (resource->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) {
                    flags.u.LowPart |= APIC_LEVEL_TRIGGER;
                }
                if (resource->AcpiConform & INTERRUPT_ACPICONFORM_POLARITY) {
                    flags.u.LowPart |= APIC_ACTIVE_LOW;
                }
            }
        }
    }
    TRACE("__GetApicConfiguration returns=0x%x:0x%x", flags.u.HighPart, flags.u.LowPart);
    return flags.QuadPart;
}

static uuid_t
__AllocateSoftwareVector(
    _In_ InterruptDescriptor_t* deviceInterrupt,
    _In_ unsigned int           flags)
{
    uuid_t result = 0;
    
    // Is it fixed?
    if ((flags & INTERRUPT_VECTOR) ||
        deviceInterrupt->Line != INTERRUPT_NONE) {

        result = (uuid_t)deviceInterrupt->Line;

        // Fixed by vector?
        if (flags & INTERRUPT_VECTOR) {
            result = InterruptGetLeastLoaded(deviceInterrupt->Vectors, INTERRUPT_MAXVECTORS);
        }

        // @todo verify proper fixed lines
    } else if (deviceInterrupt->Line == INTERRUPT_NONE) {
        int Vectors[INTERRUPT_SOFTWARE_END - INTERRUPT_SOFTWARE_BASE];
        int i;
        for (i = 0; i < (INTERRUPT_SOFTWARE_END - INTERRUPT_SOFTWARE_BASE); i++) {
            Vectors[i] = (INTERRUPT_SOFTWARE_BASE + i);
        }
        result = InterruptGetLeastLoaded(Vectors, i);
    } else {
        assert(0);
    }
    return result;
}

oserr_t
InterruptResolve(
    _In_  InterruptDescriptor_t* deviceInterrupt,
    _In_  unsigned int           flags,
    _Out_ uuid_t*                tableIndex)
{
    // Message routing is composed only by InterruptMessageVector.
    if (flags & INTERRUPT_MSI) {
        return OS_EINVALPARAMS;
    }

    if (!(flags & INTERRUPT_SOFT)) {
        if (flags & INTERRUPT_VECTOR) {
            int Vectors[INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE];
            int i;
            Vectors[INTERRUPT_MAXVECTORS] = INTERRUPT_NONE;
            for (i = 0; i < INTERRUPT_MAXVECTORS; i++) {
                if (deviceInterrupt->Vectors[i] == INTERRUPT_NONE
                    || i == (INTERRUPT_MAXVECTORS - 1)) {
                    Vectors[i] = INTERRUPT_NONE;
                    break;
                }
                Vectors[i] = (INTERRUPT_PHYSICAL_BASE + deviceInterrupt->Vectors[i]);
            }

            deviceInterrupt->Line = InterruptGetLeastLoaded(Vectors, i);

            // Adjust to physical
            if (deviceInterrupt->Line != INTERRUPT_NONE) {
                deviceInterrupt->Line -= INTERRUPT_PHYSICAL_BASE;
            }
        }

        // Do we need to override the source?
        if (deviceInterrupt->Line != INTERRUPT_NONE) {
            // Now lookup in ACPI overrides if we should
            // change the global source
            for (int i = 0; i < GetMachine()->NumberOfOverrides; i++) {
                if (GetMachine()->Overrides[i].SourceLine == deviceInterrupt->Line) {
                    deviceInterrupt->Line        = GetMachine()->Overrides[i].DestinationLine;
                    deviceInterrupt->AcpiConform = GetMachine()->Overrides[i].OverrideFlags;
                }
            }
        }
        *tableIndex = INTERRUPT_PHYSICAL_BASE + (uuid_t)deviceInterrupt->Line;
    }
    else {
        *tableIndex = __AllocateSoftwareVector(deviceInterrupt, flags);
    }

    return OS_EOK;
}

oserr_t
InterruptValidateFixedLine(
    _In_ int line)
{
    // A fixed x86 device line is the number firmware gives: an ISA IRQ (0 to
    // 15) or a GSI, before any MADT interrupt source override. The ACPI bus
    // hands the GSIV of a descriptor on as it is. InterruptResolve applies
    // the override when the line is reserved, so the pin the line ends on may
    // differ from it. This check runs once with that number (__ReserveGroup)
    // and once with the overridden pin (__ResolveGsiv in ic.c), so it applies
    // no override itself. The caller checks that an I/O APIC owns the line.
    // An override that moves an ISA IRQ to a pin of another I/O APIC is
    // refused there, as the controller of the number and of the pin differ.
    // Every line must have a physical vector (INTERRUPT_PHYSICAL_BASE plus
    // the line, below INTERRUPT_PHYSICAL_END).
    if (line < 0 || line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
InterruptConfigure(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    SystemInterruptController_t* ic = NULL;
    int      pin;
    uint64_t apicFlags;
    uuid_t   tableIndex;
    
    union {
        struct {
            uint32_t Lo;
            uint32_t Hi;
        } Parts;
        uint64_t Full;
    } ApicExisting;
    
    // Debug
    TRACE("InterruptConfigure(Vector 0x%" PRIxIN ", Enable %i)", resource->TableIndex, enable);

    // Is this a software interrupt? Don't install
    if (resource->Flags & (INTERRUPT_SOFT | INTERRUPT_MSI)) {
        return OS_EOK;
    }

    // Are we disabling? Skip configuration
    if (enable == 0) {
        goto UpdateEntry;
    }

    // Determine the kind of apic configuration
    tableIndex = (resource->TableIndex & 0xFF);
    apicFlags  = __GetApicConfiguration(resource);
    apicFlags  |= tableIndex;

    // Trace
    TRACE("Calculated flags for interrupt: 0x%" PRIxIN " (TableIndex %" PRIuIN ")", LODWORD(apicFlags), tableIndex);

    // If this is an (E)ISA interrupt make sure it's configured
    // properly in the PIC/ELCR
    if (resource->Source < NUM_ISA_INTERRUPTS) {
        // ISA Interrupts can be level triggered
        // so make sure we configure it for level triggering
        if (apicFlags & APIC_LEVEL_TRIGGER) {
            PicConfigureLine(resource->Source, -1, 1);
        }
    }

UpdateEntry:
    if (GetApicInterruptMode() == InterruptMode_PIC) {
        PicConfigureLine(resource->Source, enable, -1);
    }
    else {
        // If Apic Entry is located, we need to adjust
        ic = resource->Controller;
        pin = resource->Source - ic->Line.InterruptLineBase;
        if (pin >= 0 && pin < ic->Line.NumberOfInterruptLines) {
            if (enable == 0) {
                ApicWriteIoEntry(ic, pin, APIC_MASKED);
            } else {
                ApicExisting.Full = ApicReadIoEntry(ic, pin);

                // Sanity, we can't just override the existing interrupt vector
                // so if it's already installed, we modify the table-index
                if (!(ApicExisting.Parts.Lo & APIC_MASKED)) {
                    uuid_t ExistingIndex = LOBYTE(LOWORD(ApicExisting.Parts.Lo));
                    if (ExistingIndex != tableIndex) {
                        FATAL(FATAL_SCOPE_KERNEL, "Table index for already installed interrupt: %" PRIuIN "",
                              tableIndex);
                    }
                } else {
                    // Unmask the irq in the io-apic
                    TRACE("Installing source %i => 0x%" PRIxIN "", resource->Source, LODWORD(apicFlags));
                    ApicWriteIoEntry(ic, pin, apicFlags);
                }
            }
        } else {
            ERROR("Failed to derive io-apic for source %i", resource->Source);
            return OS_EUNKNOWN;
        }
    }
    return OS_EOK;
}

irqstate_t
InterruptDisable(void)
{
    irqstate_t irqState;

    // When we disable or enable interrupts out-right, let's always return
    // previous state to allow the caller to restore a previous state. This
    // is useful for irq-spinlocks.
    irqState = InterruptSaveState();

    // Disable the current interrupt context, and return the previous state.
    __cli();
    return irqState;
}

irqstate_t
InterruptEnable(void)
{
    irqstate_t irqState;

    // When we disable or enable interrupts out-right, let's always return
    // previous state to allow the caller to restore a previous state. This
    // is useful for irq-spinlocks.
    irqState = InterruptSaveState();

    // Enable current state, and return the state before this enable.
    __sti();
    return irqState;
}

irqstate_t
InterruptRestoreState(
        _In_ irqstate_t State)
{
    if (State != 0) {
        return InterruptEnable();
    }
    else {
        return InterruptDisable();
    }
}

irqstate_t
InterruptSaveState(void)
{
    if (__getflags() & EFLAGS_INTERRUPT_FLAG) {
        return 1;
    }
    else {
        return 0;
    }
}

int
InterruptIsDisabled(void)
{
    return !InterruptSaveState();
}


uint32_t
InterruptsGetPriority(void)
{
    return ApicGetTaskPriority();
}

void
InterruptsSetPriority(uint32_t Priority)
{
    ApicSetTaskPriority(Priority);
}

void
InterruptsAcknowledge(int Source, uint32_t TableIndex)
{
    ApicSendEoi(Source, TableIndex);
}
