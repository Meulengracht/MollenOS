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
 * PCI interrupt routing from the ACPI namespace: the _PRT of a bus and the
 * link devices it names, and on x86 the setup of the link devices. See
 * pci.h.
 *
 * The answer is a GSI with interrupt conform flags
 * (INTERRUPT_ACPICONFORM_*), which deviced's PCI code hands to the kernel's
 * interrupt path.
 *
 * On x86 a link device (PNP0C0F) can route its interrupt to one of several
 * IRQs. _PRS lists the IRQs it can use, _CRS gives the one it uses now and
 * _SRS sets one. AcpiPciLinksSetup runs once after the namespace has loaded.
 * A link that firmware set up keeps its IRQ. Every other link gets the IRQ
 * of its _PRS with the lowest penalty, as Linux's drivers/acpi/pci_link.c
 * picks it (__LinkPenalty). A query then reads _CRS and answers with the
 * trigger, polarity and sharing of the matching _PRS entry. On AArch64 a link
 * has one fixed interrupt in _CRS and nothing is set up.
 */

#include <firmware/acpi/pci.h>
#include <os/syslog.h>
#include <os/types/interrupt.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// GIC interrupt IDs that a PCI interrupt may use. IDs below 32 belong to a
// single CPU (SGIs and PPIs), and IDs 1020 to 1023 are special. The extended
// SPI range is 4096 to 5119. The GIC driver checks the limit of the real
// hardware when the interrupt is allocated.
#define __GIC_SPI_FIRST          32U
#define __GIC_SPI_LAST           1019U
#define __GIC_EXTENDED_SPI_FIRST 4096U
#define __GIC_EXTENDED_SPI_COUNT 1024U

// The conform flags of a GSI that a _PRT entry names directly. Such a line is
// level triggered and shared. Its polarity comes from the architecture:
// x86 routes PCI INTx active low, and the GIC only has active high
// (INTERRUPT_ACPICONFORM_POLARITY set means active low).
#if defined(__i386__) || defined(__amd64__)
#define __DIRECT_GSI_CONFORM (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED | \
    INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY | INTERRUPT_ACPICONFORM_SHAREABLE)
#else
#define __DIRECT_GSI_CONFORM (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED | \
    INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_SHAREABLE)
#endif

// The argument of \_PIC: 0 is the 8259 PIC, 1 the I/O APIC and 2 the I/O
// SAPIC (ACPI 6.5, section 5.8.1).
#define __PIC_MODEL_IO_APIC 1

// The most IRQs of one link's _PRS that are looked at.
#define __LINK_CHOICES_MAX  64U

/**
 * Where the reading of a link's _CRS (its current resources) is. We accept a
 * list with exactly one interrupt entry followed by the end marker.
 */
enum __PciLinkScan {
    __PciLinkEmpty,
    __PciLinkInterruptFound,
    __PciLinkEnded
};

// Holds the interrupt found while reading a link's _CRS. The result is only
// used once the whole list has been checked.
struct __CurrentPciLink {
    struct AcpiPciInterrupt Interrupt;
    enum __PciLinkScan      Scan;
};

static ACPI_STATUS
__ValidatePrt(
    _In_ const ACPI_BUFFER* buffer)
{
    ACPI_PCI_ROUTING_TABLE* entry;
    size_t                  offset = 0;
    size_t                  sourceOffset = offsetof(ACPI_PCI_ROUTING_TABLE, Source);
    uint32_t                length;
    uint32_t                function;

    while (buffer->Length - offset >= sizeof(length)) {
        memcpy(&length, (const char*)buffer->Pointer + offset, sizeof(length));
        if (!length) {
            return AE_OK;
        }

        if (length > buffer->Length - offset || length <= sourceOffset ||
            (length & (sizeof(UINT64) - 1))) {
            return AE_BAD_DATA;
        }

        entry = (void*)((char*)buffer->Pointer + offset);
        function = entry->Address & 0xffff;
        if (entry->Address >> 32 || (entry->Address >> 16) > 31 || entry->Pin > 3) {
            return AE_BAD_DATA;
        }

        if (function > 7 && function != 0xffff) {
            return AE_BAD_DATA;
        }

        if (!memchr(entry->Source, 0, length - sourceOffset)) {
            return AE_BAD_DATA;
        }

        offset += length;
    }
    return AE_BAD_DATA;
}

oserr_t
AcpiPciRoute(
    _In_  ACPI_HANDLE                bus,
    _In_  const struct AcpiPciQuery* query,
    _Out_ struct AcpiPciInterrupt*   result)
{
    ACPI_BUFFER             buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_PCI_ROUTING_TABLE* entry;
    ACPI_PCI_ROUTING_TABLE* match = NULL;
    ACPI_STATUS             acpiStatus;
    oserr_t                 status = OS_ENOENT;
    size_t                  offset;
    uint32_t                function;
    int                     exact;
    int                     matchedExact = 0;

    acpiStatus = AcpiGetIrqRoutingTable(bus, &buffer);
    if (ACPI_FAILURE(acpiStatus)) {
        return acpiStatus == AE_NOT_FOUND ? OS_ENOENT : OS_EUNKNOWN;
    }

    if (ACPI_FAILURE(__ValidatePrt(&buffer))) {
        status = OS_EINVALPARAMS;
        goto exit;
    }

    // Match the device/function from _ADR, including the ACPI function wildcard.
    // A route for the exact function wins over a wildcard route, and two routes
    // that match equally well are ambiguous. Swizzling is only done by the PCI
    // bus code, never here.
    for (offset = 0; ; offset += entry->Length) {
        entry = (void*)((char*)buffer.Pointer + offset);
        if (!entry->Length) {
            break;
        }
        function = entry->Address & 0xffff;
        if ((entry->Address >> 16) != query->Address.Device || entry->Pin != query->Pin - 1U) {
            continue;
        }
        exact = function == query->Address.Function;
        if (!exact && function != 0xffff) {
            continue;
        }
        if (match && matchedExact == exact) {
            status = OS_EINVALPARAMS;
            goto exit;
        }
        if (!match || exact) {
            match = entry;
            matchedExact = exact;
        }
    }

    if (!match) {
        goto exit;
    }

    if (!match->Source[0]) {
        if (match->SourceIndex > INT32_MAX) {
            status = OS_EINVALPARAMS;
            goto exit;
        }
        result->Line = (int32_t)match->SourceIndex;
        result->Conform = __DIRECT_GSI_CONFORM;
        status = OS_EOK;
        goto exit;
    }

    status = AcpiPciResolveLink(bus, match, result);
    if (status != OS_EOK) {
        WARNING("ACPI PCI: link %s resolution failed (%u)", match->Source, status);
    }

exit:
    AcpiOsFree(buffer.Pointer);
    return status;
}

#if !defined(__i386__) && !defined(__amd64__)
static bool
__IsSharedGicInterrupt(
    _In_ uint32_t id)
{
    if (id >= __GIC_SPI_FIRST && id <= __GIC_SPI_LAST) {
        return true;
    }
    return id >= __GIC_EXTENDED_SPI_FIRST && id - __GIC_EXTENDED_SPI_FIRST < __GIC_EXTENDED_SPI_COUNT;
}

static ACPI_STATUS
__ReadCurrentPciLinkResource(
    _In_    ACPI_RESOURCE*          resource,
    _InOut_ void*                   context)
{
    struct __CurrentPciLink*     link = context;
    ACPI_RESOURCE_EXTENDED_IRQ* irq;

    if (resource->Type == ACPI_RESOURCE_TYPE_END_TAG) {
        if (link->Scan == __PciLinkInterruptFound) {
            link->Scan = __PciLinkEnded;
        }
        return AE_OK;
    }

    if (link->Scan != __PciLinkEmpty || resource->Type != ACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        return AE_SUPPORT;
    }

    if (resource->Length < ACPI_RS_SIZE(ACPI_RESOURCE_EXTENDED_IRQ)) {
        return AE_AML_BAD_RESOURCE_LENGTH;
    }

    irq = &resource->Data.ExtendedIrq;
    if (irq->InterruptCount != 1 || irq->ProducerConsumer != ACPI_CONSUMER ||
        irq->Triggering != ACPI_LEVEL_SENSITIVE || irq->Polarity != ACPI_ACTIVE_HIGH ||
        irq->Shareable > ACPI_SHARED || irq->ResourceSource.StringLength != 0) {
        return AE_SUPPORT;
    }

    // PCI devices can only use shared interrupts (SPIs).
    if (!__IsSharedGicInterrupt(irq->Interrupts[0])) {
        return AE_SUPPORT;
    }

    // The _CRS gives us the interrupt number (GSI) to use as it is. We keep its
    // shared flag. Interrupts in this range (SPIs) are always shareable between
    // devices on the Arm side, even when the resource says exclusive.
    link->Interrupt.Line = (int32_t)irq->Interrupts[0];
    link->Interrupt.Conform = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED |
        INTERRUPT_ACPICONFORM_TRIGGERMODE;
    if (irq->Shareable == ACPI_SHARED) {
        link->Interrupt.Conform |= INTERRUPT_ACPICONFORM_SHAREABLE;
    }
    link->Scan = __PciLinkInterruptFound;
    return AE_OK;
}
#endif

void
AcpiPciSetInterruptModel(void)
{
#if defined(__i386__) || defined(__amd64__)
    ACPI_OBJECT      argument;
    ACPI_OBJECT_LIST arguments = { 1, &argument };
    ACPI_STATUS      status;

    // \_PIC tells the firmware which interrupt controller the OS uses, and
    // _PRT answers routes for that controller. Vali uses the I/O APIC.
    argument.Type = ACPI_TYPE_INTEGER;
    argument.Integer.Value = __PIC_MODEL_IO_APIC;

    status = AcpiEvaluateObject(NULL, "\\_PIC", &arguments, NULL);
    if (status == AE_NOT_FOUND) {
        DEBUG("acpi: the firmware has no \\_PIC, its _PRT has one set of routes");
    } else if (ACPI_FAILURE(status)) {
        WARNING("acpi: \\_PIC(1) failed (%s), _PRT may give the routes of the 8259 PIC",
                AcpiFormatException(status));
    } else {
        DEBUG("acpi: \\_PIC(1), _PRT gives the routes of the I/O APIC");
    }
#endif
}

#if defined(__i386__) || defined(__amd64__)
/**
 * One IRQ that a link device can use, from its _PRS. The descriptor kind
 * (IRQ or Extended IRQ) and the flags are written back as they are when _SRS
 * selects the IRQ, and a query answers with the flags.
 */
struct __LinkChoice {
    uint32_t Irq;
    uint8_t  Kind;
    uint8_t  Triggering;
    uint8_t  Polarity;
    uint8_t  Shareable;
};

/**
 * The IRQs of one link's _PRS, in firmware order. At most
 * __LINK_CHOICES_MAX are kept, the limit the kernel's selection had.
 */
struct __LinkChoices {
    struct __LinkChoice Entries[__LINK_CHOICES_MAX];
    uint32_t            Count;
};

/**
 * What a link's _CRS says it uses now. Disabled is a _CRS without an IRQ, or
 * with an IRQ descriptor that lists none.
 */
enum __LinkCurrentState {
    __LinkCurrentDisabled,
    __LinkCurrentFound
};

struct __LinkCurrent {
    enum __LinkCurrentState State;
    uint32_t                Irq;
};

// The penalties of Linux's drivers/acpi/pci_link.c. An IRQ with a lower
// penalty is a better choice. One that reaches __PENALTY_ISA_ALWAYS is never
// chosen.
#define __PENALTY_PCI_POSSIBLE (16U * 16U)
#define __PENALTY_PCI_USING    (16U * 16U * 16U)
#define __PENALTY_ISA_TYPICAL  (16U * 16U * 16U * 16U)
#define __PENALTY_ISA_USED     (16U * 16U * 16U * 16U * 16U)
#define __PENALTY_ISA_ALWAYS   (16U * 16U * 16U * 16U * 16U * 16U)

// The ISA IRQs of a PC: the timer, the keyboard and the cascade (0 to 2)
// are never used, 3 to 8 usually belong to ISA devices, 9 to 11 are free for
// PCI and 12 to 15 are used by the mouse, the FPU and the IDE controllers.
#define __ISA_IRQ_COUNT 16U
static const uint32_t g_isaPenalties[__ISA_IRQ_COUNT] = {
    __PENALTY_ISA_ALWAYS, __PENALTY_ISA_ALWAYS, __PENALTY_ISA_ALWAYS,
    __PENALTY_ISA_TYPICAL, __PENALTY_ISA_TYPICAL, __PENALTY_ISA_TYPICAL,
    __PENALTY_ISA_TYPICAL, __PENALTY_ISA_TYPICAL, __PENALTY_ISA_TYPICAL,
    0, 0, 0,
    __PENALTY_ISA_USED, __PENALTY_ISA_USED, __PENALTY_ISA_USED, __PENALTY_ISA_USED
};

/**
 * What the setup knows of one link device.
 *   Handle   The link device.
 *   Name     Its name as the first _PRT entry wrote it, for the log.
 *   State    Read means _PRS and _CRS were read. Failed links take no part
 *            in the setup.
 *   Choices  The IRQs of its _PRS.
 *   Current  The IRQ it uses, once firmware or _SRS set one that its _PRS
 *            lists.
 */
enum __LinkState {
    __LinkRead,
    __LinkFailed
};

struct __Link {
    ACPI_HANDLE           Handle;
    char*                 Name;
    enum __LinkState      State;
    struct __LinkChoices* Choices;
    struct __LinkCurrent  Current;
};

/**
 * Where the IRQ of the SCI is and what it costs (Linux's
 * acpi_penalize_sci_irq). A link may share the SCI only when it is level
 * triggered and active low, as PCI interrupts are.
 */
struct __SciPenalty {
    int      Present;
    uint32_t Irq;
    uint32_t Penalty;
};

/**
 * The state of the setup: every link the _PRT entries name, once, and the
 * penalties of the ISA IRQs, which grow as links take IRQs.
 */
struct __LinkSetup {
    struct __Link*      Links;
    uint32_t            LinkCount;
    uint32_t            IsaPenalties[__ISA_IRQ_COUNT];
    struct __SciPenalty Sci;
};

static void
__AddChoice(
    _InOut_ struct __LinkChoices* choices,
    _In_    uint8_t               kind,
    _In_    uint32_t              irq,
    _In_    uint8_t               triggering,
    _In_    uint8_t               polarity,
    _In_    uint8_t               shareable)
{
    struct __LinkChoice* choice;

    if (choices->Count == __LINK_CHOICES_MAX) {
        WARNING("ACPI PCI: a link lists more than %u IRQs, IRQ %u and later ones are left out",
                __LINK_CHOICES_MAX, irq);
        return;
    }

    choice = &choices->Entries[choices->Count++];
    choice->Irq = irq;
    choice->Kind = kind;
    choice->Triggering = triggering;
    choice->Polarity = polarity;
    choice->Shareable = shareable;
}

// Called by ACPICA for each descriptor of a link's _PRS. IRQ and Extended
// IRQ descriptors add their IRQs. Other descriptors are skipped, as are
// interrupts the link produces for a child device.
static ACPI_STATUS
__ReadLinkChoice(
    _In_    ACPI_RESOURCE* resource,
    _InOut_ void*          context)
{
    struct __LinkChoices*       choices = context;
    ACPI_RESOURCE_IRQ*          irq;
    ACPI_RESOURCE_EXTENDED_IRQ* extended;
    ACPI_HANDLE                 source;
    ACPI_STATUS                 status;

    if (resource->Type == ACPI_RESOURCE_TYPE_IRQ) {
        irq = &resource->Data.Irq;
        if (irq->InterruptCount == 0) {
            WARNING("ACPI PCI: a link's _PRS has an IRQ descriptor without IRQs");
            return AE_OK;
        }
        for (UINT8 i = 0; i < irq->InterruptCount; i++) {
            __AddChoice(choices, ACPI_RESOURCE_TYPE_IRQ, irq->Interrupts[i], irq->Triggering,
                        irq->Polarity, irq->Shareable);
        }
    } else if (resource->Type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        extended = &resource->Data.ExtendedIrq;
        if (extended->InterruptCount == 0) {
            WARNING("ACPI PCI: a link's _PRS has an Extended IRQ descriptor without IRQs");
            return AE_OK;
        }
        if (extended->ProducerConsumer == ACPI_PRODUCER) {
            return AE_OK;
        }

        // An interrupt of another interrupt controller must name a device
        // that exists. The IRQ itself is used as it is, as the kernel did.
        if (extended->ResourceSource.StringLength != 0) {
            status = AcpiGetHandle(NULL, extended->ResourceSource.StringPtr, &source);
            if (ACPI_FAILURE(status)) {
                ERROR("ACPI PCI: a link's _PRS names the interrupt controller %s, which was not found: %s",
                      extended->ResourceSource.StringPtr, AcpiFormatException(status));
                return status;
            }
        }
        for (UINT8 i = 0; i < extended->InterruptCount; i++) {
            __AddChoice(choices, ACPI_RESOURCE_TYPE_EXTENDED_IRQ, extended->Interrupts[i],
                        extended->Triggering, extended->Polarity, extended->Shareable);
        }
    }
    return AE_OK;
}

// Called by ACPICA for each descriptor of a link's _CRS. The first IRQ of
// the last IRQ or Extended IRQ descriptor is the current one, as the kernel
// read it.
static ACPI_STATUS
__ReadLinkCurrent(
    _In_    ACPI_RESOURCE* resource,
    _InOut_ void*          context)
{
    struct __LinkCurrent* current = context;

    if (resource->Type == ACPI_RESOURCE_TYPE_IRQ) {
        if (resource->Data.Irq.InterruptCount == 0) {
            return AE_OK;
        }
        current->Irq = resource->Data.Irq.Interrupts[0];
        current->State = __LinkCurrentFound;
    } else if (resource->Type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        if (resource->Data.ExtendedIrq.InterruptCount == 0 ||
            resource->Data.ExtendedIrq.ProducerConsumer == ACPI_PRODUCER) {
            return AE_OK;
        }
        current->Irq = resource->Data.ExtendedIrq.Interrupts[0];
        current->State = __LinkCurrentFound;
    }
    return AE_OK;
}

// Turns an ACPICA status of a namespace read into the error of a query.
static oserr_t
__LinkError(
    _In_ ACPI_STATUS status)
{
    if (status == AE_NOT_FOUND || status == AE_SUPPORT) {
        return OS_ENOTSUPPORTED;
    }
    if (status == AE_AML_BAD_RESOURCE_LENGTH) {
        return OS_EINVALPARAMS;
    }
    return status == AE_NO_MEMORY ? OS_EOOM : OS_EUNKNOWN;
}

/**
 * @brief Reads _PRS and _CRS of one link and finds the _PRS entry of its
 * current IRQ.
 *
 * @param link       The link device.
 * @param name       The link's name in the _PRT, for the log.
 * @param choices    Receives the _PRS IRQs.
 * @param current    Receives what _CRS says.
 * @param choiceOut  Receives the _PRS entry of the current IRQ, or NULL when
 *                   the link is disabled or its current IRQ is not in _PRS.
 * @return OS_EOK, or the error of a namespace read, which is logged.
 */
static oserr_t
__ReadLink(
    _In_  ACPI_HANDLE                 link,
    _In_  const char*                 name,
    _Out_ struct __LinkChoices*       choices,
    _Out_ struct __LinkCurrent*       current,
    _Out_ const struct __LinkChoice** choiceOut)
{
    ACPI_STATUS status;

    memset(choices, 0, sizeof(struct __LinkChoices));
    current->State = __LinkCurrentDisabled;
    current->Irq = 0;
    *choiceOut = NULL;

    status = AcpiWalkResources(link, METHOD_NAME__PRS, __ReadLinkChoice, choices);
    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: link %s: reading _PRS failed: %s", name, AcpiFormatException(status));
        return __LinkError(status);
    }

    status = AcpiWalkResources(link, METHOD_NAME__CRS, __ReadLinkCurrent, current);
    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: link %s: reading _CRS failed: %s", name, AcpiFormatException(status));
        return __LinkError(status);
    }

    if (current->State != __LinkCurrentFound) {
        return OS_EOK;
    }

    // The first entry with the IRQ wins, as in the kernel.
    for (uint32_t i = 0; i < choices->Count; i++) {
        if (choices->Entries[i].Irq == current->Irq) {
            *choiceOut = &choices->Entries[i];
            break;
        }
    }
    return OS_EOK;
}

/**
 * @brief Writes one IRQ to a link with _SRS, then runs _STA, as the kernel's
 * __SetActiveInterrupt and __SelectBestIrq did.
 *
 * The buffer holds the descriptor of the _PRS entry with only this IRQ,
 * then the end tag. ACPICA turns it into AML during the call.
 */
static oserr_t
__SetLinkIrq(
    _In_ ACPI_HANDLE                link,
    _In_ const char*                name,
    _In_ const struct __LinkChoice* choice)
{
    ACPI_RESOURCE  resources[2];
    ACPI_RESOURCE* irqResource = &resources[0];
    ACPI_RESOURCE* endResource;
    ACPI_BUFFER    buffer = { sizeof(resources), resources };
    ACPI_OBJECT    deviceStatus;
    ACPI_BUFFER    statusBuffer = { sizeof(deviceStatus), &deviceStatus };
    ACPI_STATUS    status;

    // ACPI_RESOURCE ends in a flexible array, so the two descriptors are
    // placed by their Length fields, not as members of one structure.
    memset(resources, 0, sizeof(resources));
    irqResource->Length = sizeof(ACPI_RESOURCE);
    irqResource->Type = choice->Kind;
    if (choice->Kind == ACPI_RESOURCE_TYPE_IRQ) {
        irqResource->Data.Irq.Triggering = choice->Triggering;
        irqResource->Data.Irq.Polarity = choice->Polarity;
        irqResource->Data.Irq.Shareable = choice->Shareable;
        irqResource->Data.Irq.InterruptCount = 1;
        irqResource->Data.Irq.Interrupts[0] = (UINT8)choice->Irq;
    } else {
        irqResource->Data.ExtendedIrq.ProducerConsumer = ACPI_CONSUMER;
        irqResource->Data.ExtendedIrq.Triggering = choice->Triggering;
        irqResource->Data.ExtendedIrq.Polarity = choice->Polarity;
        irqResource->Data.ExtendedIrq.Shareable = choice->Shareable;
        irqResource->Data.ExtendedIrq.InterruptCount = 1;
        irqResource->Data.ExtendedIrq.Interrupts[0] = choice->Irq;
    }

    endResource = ACPI_NEXT_RESOURCE(irqResource);
    endResource->Type = ACPI_RESOURCE_TYPE_END_TAG;
    endResource->Length = sizeof(ACPI_RESOURCE);

    status = AcpiSetCurrentResources(link, &buffer);
    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: link %s: setting IRQ %u with _SRS failed: %s", name, choice->Irq,
              AcpiFormatException(status));
        return __LinkError(status);
    }

    // A link without _STA is present and enabled.
    status = AcpiEvaluateObjectTyped(link, METHOD_NAME__STA, NULL, &statusBuffer, ACPI_TYPE_INTEGER);
    if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
        ERROR("ACPI PCI: link %s: _STA after _SRS failed: %s", name, AcpiFormatException(status));
        return __LinkError(status);
    }
    return OS_EOK;
}

/**
 * @brief Adds the link a _PRT entry names to the setup, unless an earlier
 * entry named it, and reads its _PRS and _CRS. A link whose current IRQ is
 * not in its _PRS counts as disabled, so it gets one.
 *
 * @return OS_EOK, also for a link that could not be read (it is kept as
 *         failed and logged), or OS_EOOM.
 */
static oserr_t
__AddLink(
    _InOut_ struct __LinkSetup*           setup,
    _In_    ACPI_HANDLE                   bus,
    _In_    const ACPI_PCI_ROUTING_TABLE* route)
{
    const struct __LinkChoice* choice;
    struct __Link*             links;
    struct __Link*             link;
    ACPI_HANDLE                handle;
    ACPI_STATUS                acpiStatus;
    oserr_t                    status;

    acpiStatus = AcpiGetHandle(bus, (char*)route->Source, &handle);
    if (ACPI_FAILURE(acpiStatus)) {
        ERROR("ACPI PCI: link %s lookup failed: %s", route->Source, AcpiFormatException(acpiStatus));
        return OS_EOK;
    }

    for (uint32_t i = 0; i < setup->LinkCount; i++) {
        if (setup->Links[i].Handle == handle) {
            return OS_EOK;
        }
    }

    links = realloc(setup->Links, (setup->LinkCount + 1) * sizeof(struct __Link));
    if (links == NULL) {
        ERROR("ACPI PCI: no memory to note link %s", route->Source);
        return OS_EOOM;
    }
    setup->Links = links;
    link = &setup->Links[setup->LinkCount];
    memset(link, 0, sizeof(struct __Link));
    link->Handle = handle;
    link->State = __LinkFailed;

    // The _PRS list is kept off the AML thread's stack, which the
    // interpreter itself uses deeply.
    link->Name = strdup(route->Source);
    link->Choices = malloc(sizeof(struct __LinkChoices));
    if (link->Name == NULL || link->Choices == NULL) {
        ERROR("ACPI PCI: no memory to read link %s", route->Source);
        free(link->Name);
        free(link->Choices);
        return OS_EOOM;
    }
    setup->LinkCount++;

    status = __ReadLink(handle, link->Name, link->Choices, &link->Current, &choice);
    if (status != OS_EOK) {
        WARNING("ACPI PCI: link %s could not be set up, devices routed through it get no interrupt", link->Name);
        return OS_EOK;
    }
    if (choice == NULL) {
        link->Current.State = __LinkCurrentDisabled;
    }
    link->State = __LinkRead;
    return OS_EOK;
}

// Called by ACPICA for each present device. A device with a _PRT is a PCI
// bus, and each link its _PRT names is added to the setup. Direct GSIs take
// no part, as in Linux. A bad entry or link is logged and the walk goes on.
static ACPI_STATUS
__SetupBusLinks(
    _In_ ACPI_HANDLE bus,
    _In_ UINT32      level,
    _In_ void*       context,
    _In_ void**      returnValue)
{
    struct __LinkSetup*     setup = context;
    ACPI_BUFFER             buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_PCI_ROUTING_TABLE* entry;
    ACPI_STATUS             status;
    size_t                  offset;

    _CRT_UNUSED(level);
    _CRT_UNUSED(returnValue);

    status = AcpiGetIrqRoutingTable(bus, &buffer);
    if (status == AE_NOT_FOUND) {
        return AE_OK;
    }
    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: reading a _PRT failed: %s", AcpiFormatException(status));
        return AE_OK;
    }

    if (ACPI_FAILURE(__ValidatePrt(&buffer))) {
        ERROR("ACPI PCI: a _PRT is malformed, its links are not set up");
        goto exit;
    }

    for (offset = 0; ; offset += entry->Length) {
        entry = (void*)((char*)buffer.Pointer + offset);
        if (!entry->Length) {
            break;
        }
        if (!entry->Source[0]) {
            continue;
        }
        if (entry->SourceIndex != 0) {
            WARNING("ACPI PCI: link %s is named with index %u, only index 0 is supported",
                    entry->Source, entry->SourceIndex);
            continue;
        }
        if (__AddLink(setup, bus, entry) != OS_EOK) {
            break;
        }
    }

exit:
    AcpiOsFree(buffer.Pointer);
    return AE_OK;
}

/**
 * @brief Reads what the SCI costs a link (Linux's acpi_sci_ioapic_setup and
 * acpi_penalize_sci_irq). The SCI is the FADT's SCI_INT. Its trigger and
 * polarity are level and active low, unless a MADT interrupt source override
 * for it says otherwise (a "conforms" field keeps the SCI's own value). A
 * link may share it only when it is level and active low.
 */
static void
__ReadSciPenalty(
    _Out_ struct __SciPenalty* sci)
{
    ACPI_TABLE_HEADER*            table;
    ACPI_SUBTABLE_HEADER*         entry;
    ACPI_MADT_INTERRUPT_OVERRIDE* override;
    UINT16                        polarity = ACPI_MADT_POLARITY_ACTIVE_LOW;
    UINT16                        trigger = ACPI_MADT_TRIGGER_LEVEL;
    ACPI_STATUS                   status;
    uint8_t*                      end;

    sci->Present = 0;
    if (AcpiGbl_ReducedHardware) {
        return;
    }
    sci->Present = 1;
    sci->Irq = AcpiGbl_FADT.SciInterrupt;

    status = AcpiGetTable(ACPI_SIG_MADT, 1, &table);
    if (ACPI_SUCCESS(status)) {
        end = (uint8_t*)table + table->Length;
        entry = (ACPI_SUBTABLE_HEADER*)((uint8_t*)table + sizeof(ACPI_TABLE_MADT));
        while ((uint8_t*)entry + sizeof(ACPI_SUBTABLE_HEADER) <= end && entry->Length >= sizeof(ACPI_SUBTABLE_HEADER) &&
               (uint8_t*)entry + entry->Length <= end) {
            if (entry->Type == ACPI_MADT_TYPE_INTERRUPT_OVERRIDE &&
                entry->Length >= sizeof(ACPI_MADT_INTERRUPT_OVERRIDE)) {
                override = (ACPI_MADT_INTERRUPT_OVERRIDE*)entry;
                if (override->SourceIrq == sci->Irq) {
                    if ((override->IntiFlags & ACPI_MADT_POLARITY_MASK) != ACPI_MADT_POLARITY_CONFORMS) {
                        polarity = override->IntiFlags & ACPI_MADT_POLARITY_MASK;
                    }
                    if ((override->IntiFlags & ACPI_MADT_TRIGGER_MASK) != ACPI_MADT_TRIGGER_CONFORMS) {
                        trigger = override->IntiFlags & ACPI_MADT_TRIGGER_MASK;
                    }
                }
            }
            entry = (ACPI_SUBTABLE_HEADER*)((uint8_t*)entry + entry->Length);
        }
        AcpiPutTable(table);
    } else {
        DEBUG("ACPI PCI: no MADT (%s), the SCI counts as level and active low", AcpiFormatException(status));
    }

    if (trigger == ACPI_MADT_TRIGGER_LEVEL && polarity == ACPI_MADT_POLARITY_ACTIVE_LOW) {
        sci->Penalty = __PENALTY_PCI_USING;
    } else {
        sci->Penalty = __PENALTY_ISA_ALWAYS;
    }
}

/**
 * @brief What it costs a link to take an IRQ (Linux's acpi_irq_get_penalty).
 * An ISA IRQ has its entry of the table, which grows as links take it. A
 * higher IRQ costs PCI_USING per link that uses it and a share of
 * PCI_POSSIBLE per link whose _PRS lists it. The SCI adds its penalty.
 */
static uint32_t
__LinkPenalty(
    _In_ const struct __LinkSetup* setup,
    _In_ uint32_t                  irq)
{
    const struct __Link* link;
    uint32_t             penalty = 0;

    if (setup->Sci.Present && irq == setup->Sci.Irq) {
        penalty += setup->Sci.Penalty;
    }
    if (irq < __ISA_IRQ_COUNT) {
        return penalty + setup->IsaPenalties[irq];
    }

    for (uint32_t i = 0; i < setup->LinkCount; i++) {
        link = &setup->Links[i];
        if (link->State != __LinkRead) {
            continue;
        }
        if (link->Current.State == __LinkCurrentFound && link->Current.Irq == irq) {
            penalty += __PENALTY_PCI_USING;
        }
        for (uint32_t j = 0; j < link->Choices->Count; j++) {
            if (link->Choices->Entries[j].Irq == irq) {
                penalty += __PENALTY_PCI_POSSIBLE / link->Choices->Count;
            }
        }
    }
    return penalty;
}

// Fills the ISA table: Linux's start values, then a share of PCI_POSSIBLE
// for each ISA IRQ a link's _PRS lists (acpi_irq_penalty_init).
static void
__InitializeIsaPenalties(
    _InOut_ struct __LinkSetup* setup)
{
    const struct __Link* link;
    uint32_t             irq;

    memcpy(setup->IsaPenalties, g_isaPenalties, sizeof(g_isaPenalties));
    for (uint32_t i = 0; i < setup->LinkCount; i++) {
        link = &setup->Links[i];
        if (link->State != __LinkRead) {
            continue;
        }
        if (link->Choices->Count == 0 && link->Current.State == __LinkCurrentFound &&
            link->Current.Irq < __ISA_IRQ_COUNT) {
            setup->IsaPenalties[link->Current.Irq] += __PENALTY_PCI_POSSIBLE;
            continue;
        }
        for (uint32_t j = 0; j < link->Choices->Count; j++) {
            irq = link->Choices->Entries[j].Irq;
            if (irq < __ISA_IRQ_COUNT) {
                setup->IsaPenalties[irq] += __PENALTY_PCI_POSSIBLE / link->Choices->Count;
            }
        }
    }
}

// A link took an IRQ: an ISA IRQ costs PCI_USING more from now on. A higher
// IRQ is counted from the links' current IRQs (__LinkPenalty).
static void
__TakeIrq(
    _InOut_ struct __LinkSetup* setup,
    _InOut_ struct __Link*      link,
    _In_    uint32_t            irq)
{
    link->Current.State = __LinkCurrentFound;
    link->Current.Irq = irq;
    if (irq < __ISA_IRQ_COUNT) {
        setup->IsaPenalties[irq] += __PENALTY_PCI_USING;
    }
}

/**
 * @brief Gives a link without a current IRQ the IRQ of its _PRS with the
 * lowest penalty, as Linux's acpi_pci_link_allocate does: the last entry
 * first, and only a strictly lower penalty replaces it, so between equal
 * penalties the later entry wins. An IRQ whose penalty reaches ISA_ALWAYS
 * is never taken.
 *
 * @return OS_EOK, OS_ENOTSUPPORTED when the _PRS lists no IRQ or no IRQ
 *         can be taken, or the error of _SRS. Each is logged at debug level.
 */
static oserr_t
__ChooseLinkIrq(
    _InOut_ struct __LinkSetup* setup,
    _InOut_ struct __Link*      link)
{
    const struct __LinkChoices* choices = link->Choices;
    const struct __LinkChoice*  best;
    uint32_t                    bestPenalty;
    uint32_t                    penalty;
    oserr_t                     status;

    if (choices->Count == 0) {
        DEBUG("ACPI PCI: link %s has no current IRQ and its _PRS lists none", link->Name);
        return OS_ENOTSUPPORTED;
    }

    best = &choices->Entries[choices->Count - 1];
    bestPenalty = __LinkPenalty(setup, best->Irq);
    for (uint32_t i = choices->Count; i-- > 0;) {
        penalty = __LinkPenalty(setup, choices->Entries[i].Irq);
        if (bestPenalty > penalty) {
            best = &choices->Entries[i];
            bestPenalty = penalty;
        }
    }
    if (bestPenalty >= __PENALTY_ISA_ALWAYS) {
        DEBUG("ACPI PCI: link %s: every IRQ of its _PRS is taken or reserved (penalty 0x%x)", link->Name,
              bestPenalty);
        return OS_ENOTSUPPORTED;
    }

    status = __SetLinkIrq(link->Handle, link->Name, best);
    if (status != OS_EOK) {
        return status;
    }
    __TakeIrq(setup, link, best->Irq);
    DEBUG("ACPI PCI: link %s had no IRQ in use, set to IRQ %u (penalty 0x%x)", link->Name, best->Irq, bestPenalty);
    return OS_EOK;
}

/**
 * @brief Answers a _PRT route that names a link on x86: the current IRQ from
 * _CRS, with the trigger, polarity and sharing of its _PRS entry. These are
 * the flags kernel/arch/x86/components/acpi-pci.c gave. The line is not
 * marked fixed, as there.
 */
static oserr_t
__ResolveX86Link(
    _In_  ACPI_HANDLE                   bus,
    _In_  const ACPI_PCI_ROUTING_TABLE* route,
    _Out_ struct AcpiPciInterrupt*      result)
{
    struct __LinkChoices*      choices;
    struct __LinkCurrent       current;
    const struct __LinkChoice* choice;
    ACPI_HANDLE                link;
    ACPI_STATUS                acpiStatus;
    oserr_t                    status;

    if (route->SourceIndex != 0) {
        return OS_ENOTSUPPORTED;
    }

    acpiStatus = AcpiGetHandle(bus, (char*)route->Source, &link);
    if (ACPI_FAILURE(acpiStatus)) {
        ERROR("ACPI PCI: link %s lookup failed: %s", route->Source, AcpiFormatException(acpiStatus));
        return __LinkError(acpiStatus);
    }

    choices = malloc(sizeof(struct __LinkChoices));
    if (choices == NULL) {
        ERROR("ACPI PCI: no memory to read link %s", route->Source);
        return OS_EOOM;
    }

    status = __ReadLink(link, route->Source, choices, &current, &choice);
    if (status != OS_EOK) {
        goto exit;
    }
    if (choice == NULL) {
        WARNING("ACPI PCI: link %s has no current IRQ that its _PRS lists", route->Source);
        status = OS_ENOTSUPPORTED;
        goto exit;
    }

    result->Line = (int32_t)choice->Irq;
    result->Conform = INTERRUPT_ACPICONFORM_PRESENT;
    if (choice->Triggering == ACPI_LEVEL_SENSITIVE) {
        result->Conform |= INTERRUPT_ACPICONFORM_TRIGGERMODE;
    }
    if (choice->Polarity == ACPI_ACTIVE_LOW) {
        result->Conform |= INTERRUPT_ACPICONFORM_POLARITY;
    }
    if (choice->Shareable) {
        result->Conform |= INTERRUPT_ACPICONFORM_SHAREABLE;
    }

exit:
    free(choices);
    return status;
}
#endif

// Steps of the setup, all on the AML thread:
// 1. Walk every present device with a _PRT and note each link once, with its
//    _PRS and _CRS.
// 2. The ISA penalties and the penalty of the SCI.
// 3. Every link that firmware set up keeps its IRQ, which then costs more
//    for the others. Linux's acpi_irq_balance would move such a link in I/O
//    APIC mode. Vali keeps it, as the kernel's scan did, and runs no _SRS.
// 4. Every other link gets the IRQ with the lowest penalty, in walk order.
// Failures are logged per link at debug level, and the summary counts them.
void
AcpiPciLinksSetup(void)
{
#if defined(__i386__) || defined(__amd64__)
    struct __LinkSetup setup = { 0 };
    struct __Link*     link;
    uint32_t           kept = 0;
    uint32_t           chosen = 0;
    uint32_t           failed = 0;
    ACPI_STATUS        status;

    status = AcpiGetDevices(NULL, __SetupBusLinks, &setup, NULL);
    if (ACPI_FAILURE(status)) {
        ERROR("acpi: walking the namespace for PCI links failed: %s", AcpiFormatException(status));
    }

    __InitializeIsaPenalties(&setup);
    __ReadSciPenalty(&setup.Sci);

    for (uint32_t i = 0; i < setup.LinkCount; i++) {
        link = &setup.Links[i];
        if (link->State == __LinkRead && link->Current.State == __LinkCurrentFound) {
            DEBUG("ACPI PCI: link %s uses IRQ %u", link->Name, link->Current.Irq);
            __TakeIrq(&setup, link, link->Current.Irq);
            kept++;
        }
    }

    for (uint32_t i = 0; i < setup.LinkCount; i++) {
        link = &setup.Links[i];
        if (link->State != __LinkRead) {
            failed++;
            continue;
        }
        if (link->Current.State == __LinkCurrentFound) {
            continue;
        }
        if (__ChooseLinkIrq(&setup, link) == OS_EOK) {
            chosen++;
        } else {
            failed++;
        }
    }

    if (failed != 0) {
        WARNING("acpi: %u of %u PCI links have no IRQ, devices routed through them get no interrupt",
                failed, setup.LinkCount);
    }
    DEBUG("acpi: %u PCI links set up, %u kept the IRQ of firmware, %u got one", setup.LinkCount - failed, kept,
          chosen);

    for (uint32_t i = 0; i < setup.LinkCount; i++) {
        free(setup.Links[i].Name);
        free(setup.Links[i].Choices);
    }
    free(setup.Links);
#endif
}

oserr_t
AcpiPciResolveLink(
    _In_  ACPI_HANDLE                   bus,
    _In_  const ACPI_PCI_ROUTING_TABLE* route,
    _Out_ struct AcpiPciInterrupt*      result)
{
#if defined(__i386__) || defined(__amd64__)
    return __ResolveX86Link(bus, route, result);
#else
    struct __CurrentPciLink link = { 0 };
    ACPI_HANDLE             handle;
    ACPI_STATUS             status;

    // SourceIndex picks an entry in the link's _CRS list. We only handle a list
    // with a single interrupt, so anything other than 0 is not supported.
    if (route->SourceIndex != 0) {
        return OS_ENOTSUPPORTED;
    }

    status = AcpiGetHandle(bus, (char*)route->Source, &handle);
    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: link %s lookup failed (%u)", route->Source, status);
        if (status == AE_NOT_FOUND) {
            return OS_ENOTSUPPORTED;
        }
        return status == AE_NO_MEMORY ? OS_EOOM : OS_EUNKNOWN;
    }

    // ACPICA converts the resource buffer and frees it for us. The callback
    // copies the one interrupt it finds and rejects extra entries, so link only
    // holds a result we can trust when the walk succeeds.
    status = AcpiWalkResources(
        handle,
        METHOD_NAME__CRS,
        __ReadCurrentPciLinkResource,
        &link
    );
    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: link %s current resources failed (%u)", route->Source, status);
        if (status == AE_SUPPORT || status == AE_NOT_FOUND) {
            return OS_ENOTSUPPORTED;
        }
        if (status == AE_AML_BAD_RESOURCE_LENGTH) {
            return OS_EINVALPARAMS;
        }
        return status == AE_NO_MEMORY ? OS_EOOM : OS_EUNKNOWN;
    }

    if (link.Scan != __PciLinkEnded) {
        WARNING("ACPI PCI: link %s has no complete single-interrupt resource list", route->Source);
        return OS_ENOTSUPPORTED;
    }

    *result = link.Interrupt;
    return OS_EOK;
#endif
}
