/**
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
 * X86 Advanced Programmable Interrupt Controller Driver
 *  - Initialization code for boot/ap cpus
 */
#define __MODULE "APIC"
#define __TRACE

#include <component/cpu.h>
#include <arch/cpu.h>
#include <x86/layout.h>
#include <arch/irqstate.h>
#include <arch/io.h>
#include <arch/x86/arch.h>
#include <x86/cpu.h>
#include <x86/apic.h>
#include <x86/interrupt_lines.h>
#include <x86/mp.h>
#include <firmware/acpi/acpi.h>
#include <firmware/acpi/tables.h>
#include <interrupts/interrupts.h>
#include <memoryspace.h>
#include <machine.h>
#include <debug.h>
#include "internal.h"

// The processor ID of a MADT NMI entry that is for every processor.
#define __MADT_ALL_PROCESSORS 0xFF

static InterruptMode_t g_interruptMode = InterruptMode_PIC;

uintptr_t g_localApicBaseAddress = 0;

/**
 * @brief Walks the entries of the MADT. An entry that is shorter than its header, or
 * that ends after the table, ends the walk.
 *
 * @param[In] madt     The table to walk.
 * @param[In] previous The entry that the last call returned, or NULL for the first one.
 * @return The next entry, which lies inside the table with its whole length, or NULL.
 */
static const ACPI_SUBTABLE_HEADER*
__GetNextMadtEntry(
    _In_     const ACPI_TABLE_MADT*      madt,
    _In_Opt_ const ACPI_SUBTABLE_HEADER* previous)
{
    const ACPI_SUBTABLE_HEADER* entry;
    uintptr_t                   address = (uintptr_t)madt + sizeof(ACPI_TABLE_MADT);
    uintptr_t                   end     = (uintptr_t)madt + madt->Header.Length;

    if (previous != NULL) {
        address = (uintptr_t)previous + previous->Length;
    }
    if (address >= end || end - address < sizeof(ACPI_SUBTABLE_HEADER)) {
        return NULL;
    }

    entry = (const ACPI_SUBTABLE_HEADER*)address;
    if (entry->Length < sizeof(ACPI_SUBTABLE_HEADER) || entry->Length > end - address) {
        return NULL;
    }
    return entry;
}

/**
 * @brief Finds the ACPI processor ID of a core. Firmware numbers the processors on its
 * own, so this ID can differ from the ID of the local APIC. The Local APIC entry of the
 * core has both. Firmware may leave entries for processors that are not there, which
 * are not enabled and are skipped.
 *
 * @param[In]  madt           The table to search.
 * @param[In]  apicId         The ID of the core's local APIC.
 * @param[Out] processorIdOut Receives the ACPI processor ID. Unchanged on failure.
 * @return OS_EOK, or OS_ENOENT if the table has no Local APIC entry for the core.
 */
static oserr_t
__GetAcpiProcessorId(
    _In_  const ACPI_TABLE_MADT* madt,
    _In_  uuid_t                 apicId,
    _Out_ uint8_t*               processorIdOut)
{
    const ACPI_SUBTABLE_HEADER* entry = NULL;
    const ACPI_MADT_LOCAL_APIC* localApic;

    while ((entry = __GetNextMadtEntry(madt, entry)) != NULL) {
        if (entry->Type != ACPI_MADT_TYPE_LOCAL_APIC || entry->Length < sizeof(ACPI_MADT_LOCAL_APIC)) {
            continue;
        }

        localApic = (const ACPI_MADT_LOCAL_APIC*)entry;
        if ((localApic->LapicFlags & ACPI_MADT_ENABLED) && localApic->Id == apicId) {
            *processorIdOut = localApic->ProcessorId;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

/**
 * @brief Looks for an NMI entry in the MADT that names the given lvt of this core.
 *
 * @param[In] lvt The lvt to look for, 0 or 1.
 * @return The value for the lvt register, or 0 if firmware says nothing about it.
 */
static unsigned int
__GetSystemLvtByAcpi(
    _In_ uint8_t lvt)
{
    const ACPI_TABLE_HEADER*        header = NULL;
    const ACPI_TABLE_MADT*          madt;
    const ACPI_SUBTABLE_HEADER*     entry = NULL;
    const ACPI_MADT_LOCAL_APIC_NMI* nmi;
    uuid_t                          apicId;
    uint8_t                         processorId = __MADT_ALL_PROCESSORS;
    unsigned int                    lvtSetup = 0;
    oserr_t                         oserr;

    // Check for MADT presence and enumerate
    if (AcpiAvailable() != ACPI_AVAILABLE || AcpiTableFind(ACPI_SIG_MADT, 0, &header) != OS_EOK) {
        return 0;
    }

    // The NMI entries name a processor by its ACPI ID. Without a Local APIC entry
    // for this core, processorId keeps the value for all processors, so only the
    // entries for all processors match.
    madt = (const ACPI_TABLE_MADT*)header;
    apicId = ArchProcessorCoreId();
    oserr = __GetAcpiProcessorId(madt, apicId, &processorId);
    if (oserr != OS_EOK) {
        TRACE("__GetSystemLvtByAcpi: no Local APIC entry for core %u: %u", apicId, oserr);
    }

    while ((entry = __GetNextMadtEntry(madt, entry)) != NULL) {
        switch (entry->Type) {
            case ACPI_MADT_TYPE_LOCAL_APIC_NMI: {
                if (entry->Length < sizeof(ACPI_MADT_LOCAL_APIC_NMI)) {
                    WARNING("__GetSystemLvtByAcpi: NMI entry with length %u is too short, it is skipped",
                            entry->Length);
                    break;
                }

                nmi = (const ACPI_MADT_LOCAL_APIC_NMI*)entry;
                if (nmi->ProcessorId != __MADT_ALL_PROCESSORS && nmi->ProcessorId != processorId) {
                    break;
                }
                if (nmi->Lint == lvt) {
                    lvtSetup = APIC_NMI_ROUTE;
                    lvtSetup |= (AcpiGetPolarityMode(nmi->IntiFlags, 0) << 13);
                    lvtSetup |= (AcpiGetTriggerMode(nmi->IntiFlags, 0) << 15);
                }
            } break;

            case ACPI_MADT_TYPE_LOCAL_X2APIC_NMI: {
                WARNING("implement support for x2-nmi");
            } break;

            default: break;
        }
    }
    return lvtSetup;
}

/**
 * @brief Initializes the given lvt entry by checking acpi tables. If setup is not
 * specified in there, sane default values will be set.
 *
 * @param[In] lvt The lvt to initialize
 */
static void
__InitializeLvt(
    _In_ uint8_t lvt)
{
    uint32_t temp = __GetSystemLvtByAcpi(lvt);

    // Sanity - LVT 0 Default Settings
    // Always set to EXTINT and level trigger
    if (temp == 0 && lvt == 0) {
        temp = APIC_EXTINT_ROUTE | APIC_LEVEL_TRIGGER;
    }

    // Sanity - LVT 1 Default Settings
    // They can be dependent on whether the apic is integrated or a seperated chip
    if (temp == 0 && lvt == 1) {
        temp = APIC_NMI_ROUTE;
        if (!ApicIsIntegrated()) {
            temp |= APIC_LEVEL_TRIGGER;
        }
    }

    // Disable the lvt entry for all other than the boot processor
    if (ArchProcessorCoreId() != CpuCoreId(GetMachine()->Processor.Cores)) {
        temp |= APIC_MASKED;
    }
    ApicWriteLocal(APIC_LINT0_REGISTER + (lvt * 0x10), temp);
}

/**
 * @brief Blocks the line that firmware connects the 8259 to. With
 * the penalty nobody can reserve the line, by number or from a list. These
 * penalties are never taken back, so the line stays blocked until reboot.
 *
 * A line without a table index can't be reserved anyway and gets no penalty. That
 * and a failure are logged, and the boot goes on. After a failure a driver can
 * still reserve the line.
 *
 * @param[In] ioApic The io-apic that has the line.
 * @param[In] line   The line, which is the first GSI of the io-apic plus the pin.
 */
static void
__PenalizeLine(
    _In_ const X86IoApic_t* ioApic,
    _In_ int                line)
{
    int     index = X86InterruptLineToTableIndex(line);
    oserr_t oserr;

    if (index == INTERRUPT_NONE) {
        WARNING("__PenalizeLine: line %d of I/O APIC %u has no table index, its penalty is skipped",
                line, ioApic->Id);
        return;
    }

    oserr = InterruptIncreasePenalty(index);
    if (oserr != OS_EOK) {
        ERROR("__PenalizeLine: InterruptIncreasePenalty for line %d of I/O APIC %u failed: %u",
              line, ioApic->Id, oserr);
    }
}

/**
 * @brief Logs a redirection entry that firmware did not leave plain: it is not
 * masked, or its delivery mode is not fixed. A photo of the screen then shows
 * what firmware uses the pin for. A plain entry logs nothing.
 *
 * @param[In] ioApic    The io-apic that has the pin.
 * @param[In] pin       The pin, counted from 0.
 * @param[In] entry     The entry as firmware left it.
 * @param[In] legacyPin The pin of the 8259, or -1.
 */
static void
__LogFirmwareEntry(
    _In_ const X86IoApic_t* ioApic,
    _In_ int                pin,
    _In_ uint64_t           entry,
    _In_ int                legacyPin)
{
    const char* action = "masked and cleared";

    if ((entry & APIC_MASKED) && (entry & APIC_DELIVERY_MODE_MASK) == APIC_DELIVERY_MODE(APIC_MODE_FIXED)) {
        return;
    }

    if (ApicIsSmiEntry(entry)) {
        action = "left alone as an SMI entry";
    } else if (pin == legacyPin) {
        action = "masked and blocked as the route of the 8259";
    }
    DEBUG("I/O APIC %u: pin %d (GSI %d) has firmware entry 0x%016llx, %s",
          ioApic->Id, pin, ioApic->GsiBase + pin, (unsigned long long)entry, action);
}

/**
 * @brief initializes an io-apic, looks for the 8259 pin, clears out interrupts and makes sure
 * interrupts are masked. Stores the mapped address and the pin count in the record.
 *
 * @param[In] ioApic The io-apic that should be initialized.
 */
static void
__InitializeIoApic(
    _In_ X86IoApic_t* ioApic)
{
    uintptr_t originalAddress, remappedAddress;
    uint32_t  ioEntryCount;
    int       legacyPin = -1;
    int       i, j;
    oserr_t   oserr;
    TRACE("__InitializeIoApic(ioApic=%" PRIuIN ")", ioApic->Id);

    // Relocate the io-apic
    originalAddress = ioApic->PhysicalAddress;
    oserr = MemorySpaceMap(
            GetCurrentMemorySpace(),
            &(struct MemorySpaceMapOptions) {
                .Pages = &originalAddress,
                .Length = GetMemorySpacePageSize(),
                .Mask = MEMORY_MASK_32BIT,
                .Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT,
                .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_GLOBAL
            },
            &remappedAddress
    );
    if (oserr != OS_EOK) {
        ERROR("__InitializeIoApic: I/O APIC %u at 0x%llx can't be mapped: %u. It is not set up, and its lines "
              "from GSI %d can't be used",
              ioApic->Id, (unsigned long long)originalAddress, oserr, ioApic->GsiBase);
        return;
    }

    /**
     * Maximum Redirection Entry - RO. This field contains the entry number (0 being the lowest
     * entry) of the highest entry in the I/O Redirection Table. The value is equal to the number of
     * interrupt input pins for the IOAPIC minus one. The range of values is 0 through 239.
     */
    remappedAddress += (originalAddress & 0xFFF);
    ioEntryCount = ApicIoRead(remappedAddress, 1);
    ioEntryCount >>= 16;
    ioEntryCount &= 0xFF;

    // ApicSendEoi below finds the I/O APIC of a line through these.
    ioApic->Registers = remappedAddress;
    ioApic->PinCount = (int)(ioEntryCount + 1);
    TRACE("__InitializeIoApic number of interrupt pins: %" PRIiIN "", ioEntryCount);

    /**
     * Structure of IO Entry Register:
     * Bits 0 - 7: Interrupt Vector that will be raised (Valid ranges are from 0x10 - 0xFE) - Read/Write
     * Bits 8 - 10: Delivery Mode. - Read / Write
     *      - 000: Fixed Delivery, deliver interrupt to all cores listed in destination.
     *      - 001: Lowest Priority, deliver interrupt to a core running lowest priority.
     *      - 010: System Management Interrupt, must be edge triggered.
     *      - 011: Reserved
     *      - 100: NMI, deliver the interrupt to NMI signal of all cores, must be edge triggered.
     *      - 101: INIT, deliver the signal to all cores by asserting init signal
     *      - 110: Reserved
     *      - 111: ExtINT, Like fixed, requires edge triggered.
     * Bit 11: Destination Mode, determines how the destination is interpreted. 0 means
     *                           phyiscal mode (we use apic id), 1 means logical mode (we use set of processors).
     * Bit 12: Delivery Status of the interrupt, read only. 0 = IDLE, 1 = Send Pending
     * Bit 13: Interrupt Pin Polarity, Read/Write, 0 = High active, 1 = Low active
     * Bit 14: Remote IRR, read only. it is set to 0 when EOI has been recieved for that interrupt
     * Bit 15: Trigger Mode, read / write, 1 = Level sensitive, 0 = Edge sensitive.
     * Bit 16: Interrupt Mask, read / write, 1 = Masked, 0 = Unmasked.
     * Bits 17 - 55: Reserved
     * Bits 56 - 63: Destination Field, if destination mode is physical, bits 56:59 should contain
     *                                   an apic id. If it is logical, bits 56:63 defines a set of
     *                                   processors that is the destination
     */

    // Step 1 - find the i8259 connection
    for (i = 0; i <= ioEntryCount; i++) {
        uint64_t Entry = ApicReadIoEntry(ioApic->Registers, i);

        // Unmasked and ExtINT? 
        // - Then we found the i8259 cascade route and should lock it.
        if ((Entry & (APIC_MASKED | APIC_EXTINT_ROUTE)) == APIC_EXTINT_ROUTE) {
            __PenalizeLine(ioApic, ioApic->GsiBase + i);
            legacyPin = i;
            break;
        }
    }

    // Next step is to clear interrupts for the io-apic
    for (i = ioApic->GsiBase, j = 0; j <= ioEntryCount; i++, j++) {
        uint64_t Entry = ApicReadIoEntry(ioApic->Registers, j);

        __LogFirmwareEntry(ioApic, j, Entry, legacyPin);

        /* Sanitize the entry
         * We do NOT want to clear the SMI, masked or not. Its line is not blocked.
         * Firmware can leave such an entry on a line that it gives to a device, and
         * the driver of that device replaces the entry (__IoApicSetEnabled in
         * lines.c). Linux has the same rule (clear_IO_APIC_pin) */
        if (ApicIsSmiEntry(Entry)) {
            continue;
        }

        /* Make sure entry is masked */
        if (!(Entry & APIC_MASKED)) {
            Entry |= APIC_MASKED;
            ApicWriteIoEntry(ioApic->Registers, j, Entry);
            Entry = ApicReadIoEntry(ioApic->Registers, j);
        }

        /* Check if Remote IRR is set 
         * If it has been set we want to clear the 
         * interrupt status for that irq line */
        if (Entry & 0x4000) {
            /* If it's not set to level trigger, we can't clear
             * it, so modify it */
            if (!(Entry & APIC_LEVEL_TRIGGER)) {
                Entry |= APIC_LEVEL_TRIGGER;
                ApicWriteIoEntry(ioApic->Registers, j, Entry);
            }
            ApicSendEoi(i);
        }
        ApicWriteIoEntry(ioApic->Registers, j, APIC_MASKED);
    }
}

static void
__ClearApic(void)
{
    int      maxLvt = ApicGetMaxLvt();
    uint32_t temp;

    // Work around AMD Erratum 411
    ApicWriteLocal(APIC_INITIAL_COUNT, 0);

    //  Masking an LVT entry on a P6 can trigger a local APIC error
    // if the vector is zero. Mask LVTERR first to prevent this.
    if (maxLvt >= 3) {
        ApicWriteLocal(APIC_ERROR_REGISTER, INTERRUPT_LVTERROR | APIC_MASKED);
    }

    // Carefully mask these before deactivating
    temp = ApicReadLocal(APIC_TIMER_VECTOR);
    ApicWriteLocal(APIC_TIMER_VECTOR, temp | APIC_MASKED);
    temp = ApicReadLocal(APIC_LINT0_REGISTER);
    ApicWriteLocal(APIC_LINT0_REGISTER, temp | APIC_MASKED);
    temp = ApicReadLocal(APIC_LINT1_REGISTER);
    ApicWriteLocal(APIC_LINT1_REGISTER, temp | APIC_MASKED);
    if (maxLvt >= 4) {
        temp = ApicReadLocal(APIC_PERF_MONITOR);
        ApicWriteLocal(APIC_PERF_MONITOR, temp | APIC_MASKED);
    }

    // The thermal sensor entry is left as firmware set it.
    if (maxLvt >= 6) {
        temp = ApicReadLocal(APIC_CMCI);
        ApicWriteLocal(APIC_CMCI, temp | APIC_MASKED);
    }

    // Clean out apic states
    ApicWriteLocal(APIC_TIMER_VECTOR, APIC_MASKED);
    ApicWriteLocal(APIC_LINT0_REGISTER, APIC_MASKED);
    ApicWriteLocal(APIC_LINT1_REGISTER, APIC_MASKED);

    if (maxLvt >= 3) {
        ApicWriteLocal(APIC_ERROR_REGISTER, APIC_MASKED);
    }

    if (maxLvt >= 4) {
        ApicWriteLocal(APIC_PERF_MONITOR, APIC_MASKED);
    }

    if (maxLvt >= 6) {
        ApicWriteLocal(APIC_CMCI, APIC_MASKED);
    }

    // Integrated APIC (!82489DX) ?
    if (ApicIsIntegrated()) {
        // Clear ESR due to Pentium errata 3AP and 11AP
        if (maxLvt > 3) {
            ApicWriteLocal(APIC_ESR, 0);
        }
        ApicReadLocal(APIC_ESR);
    }
}

static void
__PrepareApic(
        _In_ uuid_t coreId)
{
    uint32_t temp;
    int      i, j;

    // Clear apic state and hammer the ESR to 0
    __ClearApic();

#if defined(i386) || defined(__i386__)
    if (ApicIsIntegrated()) {
        ApicWriteLocal(APIC_ESR, 0);
        ApicWriteLocal(APIC_ESR, 0);
        ApicWriteLocal(APIC_ESR, 0);
        ApicWriteLocal(APIC_ESR, 0);
    }
#endif

    ApicWriteLocal(APIC_PERF_MONITOR, APIC_NMI_ROUTE);

    // In x2APIC mode, hardware sets the logical destination and LDR is
    // read-only (MSR 0x80D). DFR has no corresponding MSR in that mode.
    // Only xAPIC accepts these writes; writing x2APIC LDR raises #GP.
    if (!ApicIsX2Apic()) {
        ApicWriteLocal(APIC_DEST_FORMAT,  0xFFFFFFFF);
        ApicWriteLocal(APIC_LOGICAL_DEST, APIC_DESTINATION(ApicComputeLogicalDestination(coreId)));
    }
    ApicSetTaskPriority(0);

    // Last thing is clear status and interrupt registers
    for (i = 8 - 1; i >= 0; i--) {
        temp = ApicReadLocal(0x100 + i * 0x10);
        for (j = 31; j >= 0; j--) {
            if (temp & (1U << j)) {
                // The register names the vector and not the line. On the boot
                // CPU no I/O APIC is mapped yet either. The local APIC needs
                // neither for the EOI.
                ApicSendEoi(APIC_NO_GSI);
            }
        }
    }
}

/**
 * @brief Initializes error registers and the ESR
 */
static void
__InitializeESR(void)
{
    int maxLvt;

    // Sanitize whether this is an integrated chip, because if not ESR is not needed
    if (!ApicIsIntegrated()) {
        return;
    }

    // Get the max level of LVT supported
    // on this local apic chip
    maxLvt = ApicGetMaxLvt();
    if (maxLvt > 3) {
        ApicWriteLocal(APIC_ESR, 0);
    }
    (void)ApicReadLocal(APIC_ESR);

    // Enable errors and clear register
    ApicWriteLocal(APIC_ERROR_REGISTER, INTERRUPT_LVTERROR);
    if (maxLvt > 3) {
        ApicWriteLocal(APIC_ESR, 0);
    }
}

static void
__EnableApic(void)
{
    uint32_t temp;

    // Enable local apic
    temp = ApicReadLocal(APIC_SPURIOUS_REG);
    temp &= ~(0x000FF);
    temp |= 0x100; // Enable Apic
#if defined(i386) || defined(__i386__)
    // This bit is reserved on P4/Xeon and should be cleared
    temp &= ~(0x200);
#endif
    temp |= INTERRUPT_SPURIOUS;
    ApicWriteLocal(APIC_SPURIOUS_REG, temp);
}

oserr_t
ApicInitialize(void)
{
    const ACPI_TABLE_HEADER* header = NULL;
    X86IoApic_t*             ioApic;
    uintptr_t originalApAddress = 0;
    uintptr_t remappedApAddress = 0;
    uuid_t    bspApicId;
    uint32_t  temporaryValue;
    oserr_t   oserr;
    TRACE("ApicInitialize()");

    // Step 1. Disable IMCR if present (to-do)
    // But the bit that tells us if IMCR is present
    // is located in the MP tables
    ArchIoWrite(DeviceIoPortBased, 0x22, 1, 0x70);
    ArchIoWrite(DeviceIoPortBased, 0x23, 1, 0x1);

    // Step 2. Get the LAPIC base 
    // So we look up the MADT table if it exists (if it doesn't
    // we should fall back to MP tables)
    if (AcpiTableFind(ACPI_SIG_MADT, 0, &header) == OS_EOK) {
        const ACPI_TABLE_MADT *MadtTable = (const ACPI_TABLE_MADT*)header;
        originalApAddress = MadtTable->Address;
    }
    else if (MpInitialize() == OS_EOK) {
        if (MpGetLocalApicAddress(&originalApAddress) != OS_EOK) {
            // Fallback to msr
            uint64_t Value = 0;
            CpuReadModelRegister(CPU_MSR_LAPIC_BASE, &Value);
            originalApAddress = (uintptr_t)Value;
        }
    }
    else {
        // Read from msr
        uint64_t Value = 0;
        CpuReadModelRegister(CPU_MSR_LAPIC_BASE, &Value);
        originalApAddress = (uintptr_t)Value;
    }

    /* x2APIC replaces the local APIC MMIO window with MSRs. Select it before
     * touching any local APIC register, or the first ID read truncates it. */
    if (ApicEnableX2Apic()) {
        g_interruptMode = InterruptMode_APICX2;
        g_localApicBaseAddress = 1; /* initialized, but deliberately not mapped */
    } else {
        TRACE("ApicInitialize local apic at 0x%" PRIxIN "", originalApAddress);
        oserr = MemorySpaceMap(
                GetCurrentMemorySpace(),
                &(struct MemorySpaceMapOptions) {
                    .Pages = &originalApAddress,
                    .Length = GetMemorySpacePageSize(),
                    .Mask = MEMORY_MASK_32BIT,
                    .Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT,
                    .PlacementFlags = MAPPING_VIRTUAL_GLOBAL | MAPPING_PHYSICAL_FIXED
                },
                &remappedApAddress
        );
        if (oserr != OS_EOK) {
            ERROR("ApicInitialize cannot map the local apic: %u", oserr);
            return oserr;
        }
        g_localApicBaseAddress = remappedApAddress + (originalApAddress & 0xFFF);
        g_interruptMode = InterruptMode_APIC;
    }
    bspApicId = ApicGetLocalId();
    TRACE("ApicInitialize local bsp id %u", bspApicId);

    // Initialize and enable the local apic for the processor
    __PrepareApic(bspApicId);
    __EnableApic();
    __InitializeLvt(0);
    __InitializeLvt(1);
    __InitializeESR();

    // Disable Apic Timer while we set up the io-apics
    // we need to be careful still
    temporaryValue = ApicReadLocal(APIC_TIMER_VECTOR);
    temporaryValue |= (APIC_MASKED | INTERRUPT_SCHEDULER);
    ApicWriteLocal(APIC_TIMER_VECTOR, temporaryValue);

    // Set the system into IoApic mode if possible by initializing
    // the io-apics. If firmware lists none, the PIC keeps the lines.
    TRACE("ApicInitialize initializing interrupt controllers");
    ioApic = ApicGetNextIoApic(NULL);
    if (ioApic) {
        while (ioApic) {
            __InitializeIoApic(ioApic);
            ioApic = ApicGetNextIoApic(ioApic);
        }
    } else {
        /* Keep the historical PIC fallback when no I/O APIC exists. Local
         * APIC register access remains x2APIC MSR based in this case. */
        g_interruptMode = InterruptMode_PIC;
    }

    // We can now enable the interrupts, as 
    // the IVT table is in place and the local apic
    // has been configured!
    TRACE("ApicInitialize enabling interrupts");
    ArchIrqStateEnable();
    ApicSendEoi(APIC_NO_GSI);
    return OS_EOK;
}

InterruptMode_t
GetApicInterruptMode(void)
{
    return g_interruptMode;
}

oserr_t
ApicIsInitialized(void)
{
    return (g_localApicBaseAddress == 0) ? OS_ENOTSUPPORTED : OS_EOK;
}

void
ApicInitializeForApplicationCore(void)
{
    // The access mode was selected by the BSP, but IA32_APIC_BASE is local
    // to each CPU. Enable x2APIC here before reading even the local APIC ID.
    if (ApicIsX2Apic()) {
        (void)ApicEnableX2Apic();
    }

    // Perform inital preperations for the APIC
    __PrepareApic(ArchProcessorCoreId());
    __EnableApic();

    // Set up the LVT channels
    __InitializeLvt(0);
    __InitializeLvt(1);

    // Set up the ESR and disable timer
    __InitializeESR();
    ApicTimerStart(0);
}
