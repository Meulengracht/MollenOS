/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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

//#define __TRACE

#include <limits.h>
#include <os/types/interrupt.h>
#include <os/types/interrupt_controller.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/interrupts/bus.h>
#include <ddk/devices/bus.h>
#include <ddk/devices/resources.h>
#include <os/syslog.h>
#include <string.h>

#include <bus/pci/acpi-node.h>
#include <bus/pci/host-private.h>
#include <bus/pci/function-handlers.h>
#include <bus/pci/config.h>
#include <bus/pci/device.h>
#include <bus/pci/discovery.h>
#include <bus/pci/interrupts.h>
#include <bus/pci/dma.h>
#include <bus/pci/isolation.h>
#include <devices.h>

#include "registers.h"

// Bit positions of the bus and device (slot) numbers in a PCI requester ID.
// The function number takes bits 2:0.
#define PCI_REQUESTER_BUS_SHIFT  8
#define PCI_REQUESTER_SLOT_SHIFT 3

static oserr_t
__PciSetBusControl(
    _In_ PciDevice_t*              device,
    _In_ struct OSIOCtlBusControl* request)
{
    uint16_t settings;
    uint16_t requested;

    TRACE("__PciSetBusControl(%u:%u:%u.%u, flags=0x%x)",
        device->Host->Identification.Segment, device->Bus, device->Slot,
        device->Function, request->Flags);

    // The device handler must allow command register changes.
    if (device->Handler != NULL && device->Handler->LockPciSettings) {
        WARNING("__PciSetBusControl: PCI settings are locked for %u:%u:%u.%u",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
        return OS_ENOTSUPPORTED;
    }

    // A BAR without an address must never answer, so decoding of its kind stays
    // off for the function. The driver can still use the other kind.
    if ((request->Flags & DEVICEMANAGER_IOCTL_MMIO_ENABLE) &&
        PciFunctionHasUnplacedBar(device->Resources.Bars, 0)) {
        WARNING("__PciSetBusControl: memory decoding refused for %u:%u:%u.%u, a memory BAR has no address",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
        return OS_ENOTSUPPORTED;
    }
    if ((request->Flags & DEVICEMANAGER_IOCTL_IO_ENABLE) &&
        PciFunctionHasUnplacedBar(device->Resources.Bars, 1)) {
        WARNING("__PciSetBusControl: I/O decoding refused for %u:%u:%u.%u, an I/O BAR has no address",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
        return OS_ENOTSUPPORTED;
    }

    // Preserve command bits that this request does not control.
    settings = PciRead16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);

    // Reset these bits before applying the requested state.
    settings &= ~(PCI_COMMAND_BUSMASTER | PCI_COMMAND_FASTBTB
                  | PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO | PCI_COMMAND_INTDISABLE);

    // Keep INTx disabled until the MSI reservation is released.
    if (device->Msi.Stage != PciMsiUnused || !(request->Flags & DEVICEMANAGER_IOCTL_ENABLE)) {
        settings |= PCI_COMMAND_INTDISABLE;
    }

    // I/O and memory decoding.
    if (request->Flags & DEVICEMANAGER_IOCTL_MMIO_ENABLE) {
        settings |= PCI_COMMAND_MMIO;
    }
    if (request->Flags & DEVICEMANAGER_IOCTL_IO_ENABLE) {
        settings |= PCI_COMMAND_PORTIO;
    }

    // Bus mastering.
    if (request->Flags & DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE) {
        settings |= PCI_COMMAND_BUSMASTER;
    }

    // Fast back-to-back transactions.
    if (request->Flags & DEVICEMANAGER_IOCTL_FASTBTB_ENABLE) {
        settings |= PCI_COMMAND_FASTBTB;
    }

    // Memory write and invalidate is enabled here but never cleared.
    if (request->Flags & DEVICEMANAGER_IOCTL_MEMWRTINVD_ENABLE) {
        settings |= PCI_COMMAND_MEMWRITE;
    }

    requested = settings;
    if (device->Msix != NULL) {
        // Keep memory access enabled and interrupts disabled until the MSI-X
        // table is restored and unmapped. Save the requested bits for release.
        settings |= PCI_COMMAND_INTDISABLE | PCI_COMMAND_MMIO;
    }

    PciWrite16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, settings);

    if (device->Msix != NULL) {
        PciMsixUpdateCommand(device->Msix, requested);
    }

    // Save the requested INTx state for release to restore. INTx must stay
    // disabled in hardware while MSI is reserved.
    if (device->Msi.Stage != PciMsiUnused) {
        device->Msi.Command &= ~PCI_COMMAND_INTDISABLE;
        if (!(request->Flags & DEVICEMANAGER_IOCTL_ENABLE)) {
            device->Msi.Command |= PCI_COMMAND_INTDISABLE;
        }
    }
    return OS_EOK;
}

static oserr_t
__PciIoctlDevice(
    _In_    PciDevice_t* device,
    _In_    int          direction,
    _In_    unsigned int reg,
    _InOut_ size_t*      value,
    _In_    size_t       width)
{
    size_t limit = device->Host->IsExtended ? PCI_EXPRESS_CONFIG_SPACE_SIZE : PCI_CONFIG_SPACE_SIZE;

    TRACE("__PciIoctlDevice(%u:%u:%u.%u, direction=%i, reg=0x%x, width=%u)",
        device->Host->Identification.Segment, device->Bus, device->Slot,
        device->Function, direction, reg, (unsigned)width);

    // Configuration accesses must be 1, 2 or 4 bytes, aligned to their width,
    // and within the host's configuration space.
    if (direction != DEVICEMANAGER_IOCTL_EXT_READ && direction != DEVICEMANAGER_IOCTL_EXT_WRITE) {
        WARNING("__PciIoctlDevice invalid direction %i", direction);
        return OS_EINVALPARAMS;
    }

    if (width != 1 && width != 2 && width != 4) {
        WARNING("__PciIoctlDevice invalid access width %llu", (unsigned long long)width);
        return OS_EINVALPARAMS;
    }
    
    if (reg >= limit || width > limit - reg || (reg & (width - 1)) != 0) {
        WARNING("__PciIoctlDevice invalid register 0x%x, width %u, limit %u",
            reg, (unsigned)width, (unsigned)limit);
        return OS_EINVALPARAMS;
    }

    if (direction == DEVICEMANAGER_IOCTL_EXT_READ) {
        *value = PciDeviceRead(device, reg, width);
        return OS_EOK;
    }

    // The first 0x40 bytes hold the command, BAR and routing registers. Drivers
    // must change these through the bus control calls, never with a raw write.
    // The offset is unsigned and already range-checked, so reg < 0x40 also
    // catches wide writes that start below 0x40 and run past it.
    if (reg < PCI_STANDARD_HEADER_SIZE) {
        WARNING("__PciIoctlDevice: raw header write at 0x%x is forbidden", reg);
        return OS_EPERMISSIONS;
    }

    // Block writes while MSI or MSI-X is reserved. The interrupt code must be
    // able to restore the saved configuration when the reservation is released.
    if (device->Msi.Stage != PciMsiUnused || device->Msix != NULL) {
        WARNING("__PciIoctlDevice write blocked by an active interrupt reservation");
        return OS_EBUSY;
    }

    if (device->Handler != NULL && device->Handler->LockPciSettings) {
        WARNING("__PciIoctlDevice configuration writes blocked by device policy");
        return OS_ENOTSUPPORTED;
    }

    PciDeviceWrite(device, reg, (uint32_t)*value, width);
    return OS_EOK;
}

oserr_t
PciDeviceAddReference(
    _InOut_ PciDevice_t* device)
{
    // Child buses and the PCI registry share this count. All references must
    // be released before the host can free the device and its attachment.
    PciCriticalSectionEnter();
    // An overflow would make a device still in use appear unused.
    if (device->HostBusReferences == UINT_MAX) {
        PciCriticalSectionLeave();
        ERROR("PciDeviceAddReference: reference count exhausted for %u:%u:%u.%u (%u)",
            device->Host->Identification.Segment, device->Bus, device->Slot,
            device->Function, OS_EOVERFLOW);
        return OS_EOVERFLOW;
    }
    
    device->HostBusReferences++;
    PciCriticalSectionLeave();
    return OS_EOK;
}

void
PciDeviceRelease(
    _InOut_ PciDevice_t* device)
{
    // The caller must hold a reference. The host cleans up hardware after all
    // references are released, outside registry callbacks.
    PciCriticalSectionEnter();
    device->HostBusReferences--;
    PciCriticalSectionLeave();
}

static oserr_t
__PciBusAddReference(
    _In_ void* context)
{
    // Registry references use the same count as child bus references.
    return PciDeviceAddReference(context);
}

static void
__PciBusRelease(
    _In_ void* context)
{
    // Release the reference added for the registry.
    PciDeviceRelease(context);
}

static uint32_t
__PciMsiRead(
    _In_ void*  context,
    _In_ size_t offset,
    _In_ size_t width)
{
    // MSI helpers use this callback to share the device's configuration path.
    return PciDeviceRead(context, offset, width);
}

static void
__PciMsiWrite(
    _In_ void*    context,
    _In_ size_t   offset,
    _In_ uint32_t value,
    _In_ size_t   width)
{
    // Keep MSI writes on the same path as other configuration updates.
    PciDeviceWrite(context, offset, value, width);
}

// Message interrupts need platform support, a message controller for the
// function and a device that a driver may bind. The query reports no
// strategies and a new reservation is refused otherwise.
static int
__PciMessageInterruptsAllowed(
    _In_ PciDevice_t* device)
{
    return PciIsMsiAvailable() && device->InterruptControllerId != UUID_INVALID &&
        PciDeviceAllowsDriverBinding(device);
}

// Answers OSIOCTLREQUEST_PCI_INTERRUPT_QUERY: which message interrupt
// strategies the device offers, and their capacity. The answer is cleared
// before any check, so a refused query reports no strategies.
static oserr_t
__PciInterruptQuery(
    _In_    PciDevice_t*                device,
    _In_    struct PciConfigOperations* access,
    _InOut_ void*                       buffer,
    _In_    size_t                      length)
{
    struct PciInterruptCapabilities capabilities;
    struct PciInterruptSupport*     support = buffer;
    oserr_t                         status;

    if (length != sizeof(struct PciInterruptSupport)) {
        WARNING("__PciInterruptQuery: invalid query length %llu for %u:%u:%u.%u",
            (unsigned long long)length, device->Host->Identification.Segment,
            device->Bus, device->Slot, device->Function);
        return OS_EINVALPARAMS;
    }

    memset(support, 0, sizeof(*support));

    // Report no strategies when policy or device type prevents their use.
    if (!__PciMessageInterruptsAllowed(device)) {
        TRACE("__PciInterruptQuery message interrupts unavailable by policy or device type");
        return OS_EOK;
    }

    status = PciInterruptProbe(access, &capabilities);
    if (status == OS_ENOTSUPPORTED) {
        TRACE("__PciInterruptQuery no message interrupt capability");
        return OS_EOK;
    }
    if (status != OS_EOK) {
        ERROR("__PciInterruptQuery: capability probe failed for %u:%u:%u.%u (%u)",
            device->Host->Identification.Segment, device->Bus, device->Slot,
            device->Function, status);
        return status;
    }

    support->ControllerID = device->InterruptControllerId;
    support->MsiCapacity = capabilities.MsiCapacity;
    support->MsixCapacity = capabilities.MsixCapacity;

    if (capabilities.MsiOffset != 0) {
        support->Strategies = INTERRUPT_STRATEGY_MSI;
    }

    // The capability can exist while its table is inaccessible. Check the
    // BAR mapping before advertising MSI-X support. A reservation turns
    // memory decoding on, so a function that must keep it off has no MSI-X.
    if (capabilities.MsixOffset != 0 && !PciFunctionHasUnplacedBar(device->Resources.Bars, 0)) {
        status = PciMsixDeviceProbe(device);
        if (status != OS_EOK) {
            WARNING("__PciInterruptQuery: MSI-X table unavailable for %u:%u:%u.%u, capability 0x%x (%u)",
                device->Host->Identification.Segment, device->Bus, device->Slot,
                device->Function, capabilities.MsixOffset, status);
        } else {
            support->Strategies |= INTERRUPT_STRATEGY_MSIX;
        }
    }
    return OS_EOK;
}

// Runs OSIOCTLREQUEST_PCI_INTERRUPT: reserve, program, enable, disable or
// release one MSI or MSI-X allocation. A device uses one strategy at a time.
static oserr_t
__PciInterruptOperate(
    _In_ PciDevice_t*                device,
    _In_ struct PciConfigOperations* access,
    _In_ const void*                 buffer,
    _In_ size_t                      length)
{
    const struct PciInterruptRequest* interrupt;
    oserr_t                           status;

    if (length != sizeof(struct PciInterruptRequest)) {
        WARNING("__PciInterruptOperate: invalid control length %llu for %u:%u:%u.%u",
            (unsigned long long)length, device->Host->Identification.Segment,
            device->Bus, device->Slot, device->Function);
        return OS_EINVALPARAMS;
    }

    interrupt = buffer;
    if (!PciInterruptRequestIsValid(interrupt)) {
        WARNING("__PciInterruptOperate: invalid operation %u for strategy %u on %u:%u:%u.%u",
            interrupt->Operation, interrupt->Strategy,
            device->Host->Identification.Segment, device->Bus, device->Slot,
            device->Function);
        return OS_EINVALPARAMS;
    }
    
    // Release the current interrupt mode before using another. MSI and MSI-X
    // each restore saved configuration that would overwrite the other's state.
    if (interrupt->Strategy == INTERRUPT_STRATEGY_MSIX && device->Msi.Stage != PciMsiUnused) {
        WARNING("__PciInterruptOperate: MSI-X operation %u conflicts with active MSI on %u:%u:%u.%u",
            interrupt->Operation, device->Host->Identification.Segment,
            device->Bus, device->Slot, device->Function);
        return OS_EBUSY;
    }
    
    if (interrupt->Strategy == INTERRUPT_STRATEGY_MSI && device->Msix != NULL) {
        WARNING("__PciInterruptOperate: MSI operation %u conflicts with active MSI-X on %u:%u:%u.%u",
            interrupt->Operation, device->Host->Identification.Segment,
            device->Bus, device->Slot, device->Function);
        return OS_EBUSY;
    }

    // New reservations require current platform support and an eligible device.
    // A release must finish even if policy changed after the reservation.
    if (interrupt->Operation == PciInterruptReserve) {
        if (!__PciMessageInterruptsAllowed(device)) {
            WARNING("__PciInterruptOperate: strategy %u reservation blocked by policy or type on %u:%u:%u.%u",
                interrupt->Strategy, device->Host->Identification.Segment,
                device->Bus, device->Slot, device->Function);
            return OS_ENOTSUPPORTED;
        }

        // An MSI-X reservation turns memory decoding on for its table.
        if (interrupt->Strategy == INTERRUPT_STRATEGY_MSIX &&
            PciFunctionHasUnplacedBar(device->Resources.Bars, 0)) {
            WARNING("__PciInterruptOperate: MSI-X reservation refused for %u:%u:%u.%u, a memory BAR has no address",
                device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
            return OS_ENOTSUPPORTED;
        }
    }
    
    if (interrupt->Strategy == INTERRUPT_STRATEGY_MSIX) {
        status = PciMsixDeviceControl(device, interrupt);
        if (status != OS_EOK) {
            ERROR("__PciInterruptOperate: MSI-X operation %u failed for %u:%u:%u.%u (%u)",
                interrupt->Operation, device->Host->Identification.Segment,
                device->Bus, device->Slot, device->Function, status);
            return status;
        }
        return OS_EOK;
    }

    status = PciMsiControl(access, &device->Msi, interrupt);
    if (status != OS_EOK) {
        ERROR("__PciInterruptOperate: MSI operation %u failed for %u:%u:%u.%u (%u)",
            interrupt->Operation, device->Host->Identification.Segment,
            device->Bus, device->Slot, device->Function, status);
        return status;
    }
    return OS_EOK;
}

// Sorts the two interrupt requests to their handler. Both share the
// configuration access callbacks below.
static oserr_t
__PciInterruptControl(
    _In_    PciDevice_t*         device,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    struct PciConfigOperations access = {
        device,
        __PciMsiRead,
        __PciMsiWrite
    };

    TRACE("__PciInterruptControl(%u:%u:%u.%u, request=%u, length=%llu)",
        device->Host->Identification.Segment, device->Bus, device->Slot,
        device->Function, request, (unsigned long long)length);

    if (buffer == NULL) {
        WARNING("__PciInterruptControl: missing buffer for request %u on %u:%u:%u.%u",
            request, device->Host->Identification.Segment, device->Bus,
            device->Slot, device->Function);
        return OS_EINVALPARAMS;
    }

    if (request == OSIOCTLREQUEST_PCI_INTERRUPT_QUERY) {
        return __PciInterruptQuery(device, &access, buffer, length);
    }
    return __PciInterruptOperate(device, &access, buffer, length);
}

// OSIOCTLREQUEST_DEVICE_RESOURCES: copies the published I/O handles of the
// device into the caller's buffer.
static oserr_t
__PciResourcesRequest(
    _In_    PciDevice_t* device,
    _InOut_ void*        buffer,
    _In_    size_t       length)
{
    struct DeviceResources* resources = buffer;

    if (buffer == NULL || length != sizeof(struct DeviceResources)) {
        WARNING("__PciResourcesRequest: invalid resources buffer for %u:%u:%u.%u, length %llu",
            device->Host->Identification.Segment, device->Bus, device->Slot,
            device->Function, (unsigned long long)length);
        return OS_EINVALPARAMS;
    }
    
    memset(resources, 0, sizeof(struct DeviceResources));
    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        if (device->PublishedIo[i].Id != UUID_INVALID) {
            resources->Registers[resources->Count++] = device->PublishedIo[i];
        }
    }
    return OS_EOK;
}

// OSIOCTLREQUEST_DEVICE_SET_STAGE: every stage enables memory decoding, and
// DeviceStart also enables the device and bus mastering. A function with a
// memory BAR without an address refuses the first two. DeviceStop is accepted.
// It leaves decoding off and turns bus mastering off. A function that works as the
// controller of its ACPI node can't be stopped.
static oserr_t
__PciStageRequest(
    _In_ PciDevice_t* device,
    _In_ void*        buffer,
    _In_ size_t       length)
{
    struct OSIOCtlBusControl stageControl = { 0 };
    enum DeviceStage         stage;
    oserr_t                  status;

    if (buffer == NULL || length != sizeof(stage)) {
        WARNING("__PciStageRequest: invalid activation buffer for %u:%u:%u.%u, length %llu",
            device->Host->Identification.Segment, device->Bus, device->Slot,
            device->Function, (unsigned long long)length);
        return OS_EINVALPARAMS;
    }
    
    stage = *(enum DeviceStage*)buffer;
    if (stage != DevicePrepare && stage != DeviceStart && stage != DeviceStop) {
        WARNING("__PciStageRequest: invalid activation stage %u for %u:%u:%u.%u",
            stage, device->Host->Identification.Segment, device->Bus,
            device->Slot, device->Function);
        return OS_EINVALPARAMS;
    }
    
    if (stage == DeviceStop) {
        // Logs its own refusal.
        status = PciAcpiNodeStop(device);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (stage != DeviceStop || !PciFunctionHasUnplacedBar(device->Resources.Bars, 0)) {
        stageControl.Flags = DEVICEMANAGER_IOCTL_MMIO_ENABLE;
    }
    if (stage == DeviceStart) {
        stageControl.Flags |= DEVICEMANAGER_IOCTL_ENABLE | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE;
    }

    PciCriticalSectionEnter();
    status = __PciSetBusControl(device, &stageControl);
    PciCriticalSectionLeave();
    if (status != OS_EOK) {
        return status;
    }

    if (stage != DeviceStop) {
        PciAcpiNodePrepare(device);
    }
    return OS_EOK;
}

// OSIOCTLREQUEST_BUS_CONTROL: changes the command register of the device.
static oserr_t
__PciBusControlRequest(
    _In_ PciDevice_t* device,
    _In_ void*        buffer,
    _In_ size_t       length)
{
    oserr_t status;

    if (buffer == NULL || length < sizeof(struct OSIOCtlBusControl)) {
        WARNING("__PciBusControlRequest: invalid bus-control buffer for %u:%u:%u.%u, length %llu",
            device->Host->Identification.Segment, device->Bus, device->Slot,
            device->Function, (unsigned long long)length);
        return OS_EINVALPARAMS;
    }

    // Bus control changes the same command register used by interrupt setup.
    PciCriticalSectionEnter();
    status = __PciSetBusControl(device, buffer);
    PciCriticalSectionLeave();
    return status;
}

// Sorts a request for one PCI function to its handler. Each handler checks
// its own buffer. Requests that touch the configuration space run inside the
// PCI critical section. The requests for the ACPI node of the function run without
// it, as an evaluation waits for the AML thread.
static oserr_t
__PciBusControl(
    _In_ void*               context,
    _In_ uuid_t              principal,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    PciDevice_t* device = context;
    oserr_t      status;

    switch (request) {
        case OSIOCTLREQUEST_DEVICE_RESOURCES:
            return __PciResourcesRequest(device, buffer, length);

        case OSIOCTLREQUEST_DEVICE_SET_STAGE:
            return __PciStageRequest(device, buffer, length);

        case OSIOCTLREQUEST_PCI_INTERRUPT_QUERY:
        case OSIOCTLREQUEST_PCI_INTERRUPT:
            // Hold the register access lock during interrupt setup so another
            // request cannot change the device configuration at the same time.
            PciCriticalSectionEnter();
            status = __PciInterruptControl(device, request, buffer, length);
            PciCriticalSectionLeave();
            return status;

        case OSIOCTLREQUEST_BUS_CONTROL:
            return __PciBusControlRequest(device, buffer, length);

        case OSIOCTLREQUEST_CONTROLLER_ENABLE:
        case OSIOCTLREQUEST_CONTROLLER_DISABLE:
            return PciAcpiNodeController(device, principal, request, buffer, length);

        case OSIOCTLREQUEST_ACPI_EVALUATE:
            return PciAcpiNodeEvaluate(device, buffer, length);

        default:
            WARNING("__PciBusControl: unsupported request %u for %u:%u:%u.%u",
                request, device->Host->Identification.Segment, device->Bus,
                device->Slot, device->Function);
            return OS_ENOTSUPPORTED;
    }
}


static oserr_t
__PciBusAccessRegister(
    _In_    void*        context,
    _In_    int          direction,
    _In_    unsigned int reg,
    _InOut_ size_t*      value,
    _In_    size_t       width)
{
    oserr_t status;

    // Bus control and MSI operations also change these registers and the saved
    // configuration. Use the same lock for all configuration access.
    PciCriticalSectionEnter();
    status = __PciIoctlDevice(context, direction, reg, value, width);
    PciCriticalSectionLeave();
    return status;
}

// Builds the requester ID that a function puts on its DMA requests. The
// IOMMU tells functions apart by this ID.
static uint32_t
__PciRequesterId(
    _In_ const PciDevice_t* device)
{
    return (device->Bus << PCI_REQUESTER_BUS_SHIFT) |
        (device->Slot << PCI_REQUESTER_SLOT_SHIFT) |
        device->Function;
}

// Fills in the path of a function below its PCI root: the bus that the path
// starts on, one step for each bridge above the function and a last step for
// the function itself (DmDmaDescription_t). The kernel needs it to find the
// IOMMU unit of the function when firmware only names a bridge above it. A
// function with more bridges above it than a path can hold is refused with one
// warning, and the description is unchanged.
static oserr_t
__PciReadDmaPath(
    _In_    const PciDevice_t*  device,
    _InOut_ DmDmaDescription_t* description)
{
    const PciDevice_t* root = device->Host->RootDevice;
    const PciDevice_t* current;
    unsigned int       length = 0;

    for (current = device; current != root; current = current->Parent) {
        length++;
    }

    if (length > DMA_PCI_PATH_MAX) {
        WARNING("__PciReadDmaPath: %u:%u:%u.%u gets no translated DMA, it has %u bridges above it and "
            "a path holds at most %u",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            length - 1, DMA_PCI_PATH_MAX - 1);
        return OS_ENOTSUPPORTED;
    }

    // The parents lead up to the root, but the path starts there. So the steps
    // are stored from the last one back. The final round is the topmost
    // device, which sits on the root bus.
    description->PathLength = (uint8_t)length;
    for (current = device; current != root; current = current->Parent) {
        length--;
        description->Path[length] = (uint8_t)((current->Slot << PCI_REQUESTER_SLOT_SHIFT) | current->Function);
        description->RootBus = (uint8_t)current->Bus;
    }
    return OS_EOK;
}

// Finds the functions whose DMA goes together with that of a function. On a
// translated host these are the members of its function group, which share a
// domain. On a direct host no IOMMU tells functions apart, and the function
// stands for itself alone.
static oserr_t
__PciReadDmaGroup(
    _In_  PciDevice_t*             device,
    _In_  enum DmDmaRouteKind      routeKind,
    _Out_ struct PciFunctionGroup* group)
{
    if (routeKind == DmDmaRouteKindTranslated) {
        return PciDeviceGetFunctionGroup(device, group);
    }

    group->Count = 1;
    group->Members[0] = device;
    return OS_EOK;
}

// Reads the DMA route of a function from its host, and the function group that
// shares the route. Call with the PCI critical section held, because the group
// check reads configuration space.
// On a translated host the function must also pass the rules of
// PciDeviceGetFunctionGroup, so that its requester ID reaches the IOMMU
// unchanged and its DMA cannot reach a device outside its group first. The host
// root device is not a PCI function and does no DMA. It is refused without the
// check, which would otherwise log a warning for it on every query.
static oserr_t
__PciReadDmaRoute(
    _In_  PciDevice_t*              device,
    _Out_ struct PciDmaDescription* configured,
    _Out_ struct PciFunctionGroup*  group)
{
    oserr_t status;

    status = PciHostGetDmaDescription(device->Host, configured);
    if (status != OS_EOK) {
        ERROR("__PciReadDmaRoute: DMA description lookup failed for %u:%u:%u.%u (%u)",
            device->Host->Identification.Segment, device->Bus, device->Slot,
            device->Function, status);
        return status;
    }

    if (configured->RouteKind == DmDmaRouteKindTranslated && device == device->Host->RootDevice) {
        TRACE("__PciReadDmaRoute: host %u root device has no translated DMA",
            device->Host->Identification.HostId);
        return OS_ENOTSUPPORTED;
    }

    // A refused function gets one warning from the check, which names the
    // function or bridge that failed.
    return __PciReadDmaGroup(device, configured->RouteKind, group);
}

// Fills in the recovery group of a function (HostId) and the other members of
// its function group. HostId is the device ID of the member with the lowest
// function number, which is the first one. A function on its own names itself.
// It is a registry ID, which is the same kind of ID for every bus. Returns
// OS_EBUSY while a member has no registry ID yet.
static oserr_t
__PciDescribeGroup(
    _In_    const PciDevice_t*             device,
    _In_    const struct PciFunctionGroup* group,
    _InOut_ DmDmaDescription_t*            description)
{
    for (unsigned int i = 0; i < group->Count; i++) {
        const PciDevice_t* member = group->Members[i];

        if (member->DeviceId == UUID_INVALID) {
            return OS_EBUSY;
        }

        if (member != device) {
            description->OtherMembers[description->OtherMemberCount++] = (DmDmaMember_t) {
                .DeviceId = member->DeviceId,
                .RequesterId = __PciRequesterId(member)
            };
        }
    }

    description->HostId = group->Members[0]->DeviceId;
    return OS_EOK;
}

static oserr_t
__PciDescribeDma(
    _In_  void*                    context,
    _Out_ struct DmDmaDescription* description)
{
    PciDevice_t*             device = context;
    struct PciDmaDescription configured;
    struct PciFunctionGroup  group;
    DmDmaDescription_t       result = { 0 };
    oserr_t                  status;

    PciCriticalSectionEnter();
    status = __PciReadDmaRoute(device, &configured, &group);
    PciCriticalSectionLeave();
    if (status != OS_EOK) {
        return status;
    }

    // Copy the host's configured DMA ranges and cache rules without turning on
    // bus mastering or changing the PCI command register.
    // HostId names the recovery group of the function, which is its function
    // group. The bus master bit of a function stops all of its DMA, so a group
    // is stopped without touching the other functions on the PCI host
    // (__PciStopDma). Functions that send with the requester ID of a bridge
    // never get here on a translated host, as __PciReadDmaRoute refuses them,
    // and on a direct host the requester ID is not used.
    status = __PciDescribeGroup(device, &group, &result);
    if (status != OS_EOK) {
        return status;
    }

    result.RouteKind = configured.RouteKind;
    result.CachePolicy = configured.CachePolicy;

    // A translated route has no ranges. The IOMMU finds the DMA domain of the
    // function by its segment and requester ID instead. The path from the root
    // bus goes along, so the kernel can find the IOMMU unit. The memory windows
    // of the root go along, so the domain can keep them out of its addresses.
    if (configured.RouteKind == DmDmaRouteKindTranslated) {
        result.AddressLimit = configured.AddressLimit;
        result.RequesterKind = DmDmaRequesterPci;
        result.Segment = device->Host->Identification.Segment;
        result.RequesterId = __PciRequesterId(device);

        // __PciReadDmaPath logs why it refuses the function.
        status = __PciReadDmaPath(device, &result);
        if (status != OS_EOK) {
            return status;
        }

        result.RootWindowCount = configured.RootWindowCount;
        memcpy(
            &result.RootWindows[0],
            &configured.RootWindows[0],
            configured.RootWindowCount * sizeof(struct PciAddressWindow)
        );
    } else {
        result.AddressLimit = UINT64_MAX;
        result.Map = configured.Map;
    }

    *description = result;
    return OS_EOK;
}

static oserr_t
__PciPrepareDma(
    _In_  void*                    context,
    _In_  uuid_t                   principal,
    _Out_ struct DmDmaDescription* description)
{
    // PCI devices do not need extra clock or power references for DMA, so
    // preparing DMA returns the same route description as DescribeDma. On a
    // translated host this repeats the group check on every bind. The check
    // logs nothing for a function that passes, alone or in a group.
    (void)principal;
    return __PciDescribeDma(context, description);
}

// Stops and releases the MSI or MSI-X reservation that a driver left, with
// the allocation saved in the reservation: Disable, then Release, as the
// driver's own release would send them. Release restores the saved message
// registers, the MSI-X table and the command bits the reservation changed.
// Only the configuration space of the function is written. The kernel
// allocation belongs to the driver's process and has already been removed
// with it, and nothing here asks the kernel. Call inside the PCI critical
// section. A failure is logged, and the reservation stays for a retry.
static void
__PciReleaseMessageInterrupts(
    _In_ PciDevice_t*                device,
    _In_ struct PciConfigOperations* access)
{
    struct PciInterruptRequest request = { 0 };
    oserr_t                    status;

    if (device->Msix != NULL) {
        request.Strategy = INTERRUPT_STRATEGY_MSIX;
        request.Allocation = PciMsixGetAllocation(device->Msix);
        request.Operation = PciInterruptDisable;
        status = PciMsixDeviceControl(device, &request);
        if (status == OS_EOK) {
            request.Operation = PciInterruptRelease;
            status = PciMsixDeviceControl(device, &request);
        }
        if (status != OS_EOK) {
            ERROR("__PciReleaseMessageInterrupts: MSI-X allocation %u of %u:%u:%u.%u stays reserved (%u)",
                request.Allocation, device->Host->Identification.Segment, device->Bus, device->Slot,
                device->Function, status);
        }
    }

    if (device->Msi.Stage != PciMsiUnused) {
        request.Strategy = INTERRUPT_STRATEGY_MSI;
        request.Allocation = device->Msi.Allocation;
        request.Operation = PciInterruptDisable;
        status = PciMsiControl(access, &device->Msi, &request);
        if (status == OS_EOK) {
            request.Operation = PciInterruptRelease;
            status = PciMsiControl(access, &device->Msi, &request);
        }
        if (status != OS_EOK) {
            ERROR("__PciReleaseMessageInterrupts: MSI allocation %u of %u:%u:%u.%u stays reserved (%u)",
                request.Allocation, device->Host->Identification.Segment, device->Bus, device->Slot,
                device->Function, status);
        }
    }
}

// DriverLost: the process of the function's driver has ended. The BARs and
// the published I/O handles stay with the function for its next driver.
// Steps:
// 1. End the controller of the function's ACPI node, so no device is told to use the
//    ended driver. This runs before the PCI critical section is entered.
// 2. Turn off bus mastering and the memory and I/O decoding in the command
//    register, so the function can no longer write memory or send message
//    interrupts. While MSI-X is reserved, memory decoding stays on until the
//    table is restored, and the release then turns it off.
// 3. Release the MSI or MSI-X reservation, so a later driver may write the
//    configuration space again (__PciIoctlDevice).
// The last two run in the PCI critical section, as every configuration write does.
// A failed step is logged, and the next one still runs.
static void
__PciDriverLost(
    _In_ void* context)
{
    PciDevice_t*               device = context;
    struct OSIOCtlBusControl   stopped = { 0 };
    struct PciConfigOperations access = {
        device,
        __PciMsiRead,
        __PciMsiWrite
    };
    oserr_t                    status;
    int                        msiReserved;
    int                        msixReserved;

    PciAcpiNodeDriverLost(device);

    PciCriticalSectionEnter();
    msiReserved = device->Msi.Stage != PciMsiUnused;
    msixReserved = device->Msix != NULL;
    status = __PciSetBusControl(device, &stopped);
    if (status != OS_EOK) {
        ERROR("__PciDriverLost: bus mastering and decoding of %u:%u:%u.%u stay as the driver left them (%u)",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);
    }
    __PciReleaseMessageInterrupts(device, &access);

    // One line names what was undone. testing/interrupt_qemu_test.py reads it.
    NOTICE("__PciDriverLost: %u:%u:%u.%u bus mastering %s, MSI %s, MSI-X %s",
        device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
        status == OS_EOK ? "off" : "unchanged",
        !msiReserved ? "unused" : (device->Msi.Stage == PciMsiUnused ? "released" : "reserved"),
        !msixReserved ? "unused" : (device->Msix == NULL ? "released" : "reserved"));
    PciCriticalSectionLeave();
}

// Tells whether the DMA of a function can be stopped at its bus master bit.
// A function that deviced serves itself (a function handler, such as RP1) is
// the host of the devices behind it. Nothing would turn its bus mastering on
// again, so it answers OS_ENOTSUPPORTED, as do bridges and the host root. A
// refusal logs a warning.
static oserr_t
__PciCheckCanStopDma(
    _In_ PciDevice_t* device)
{
    if (device == device->Host->RootDevice || device->IsBridge || device->Handler != NULL) {
        WARNING("__PciStopDma: %u:%u:%u.%u cannot be stopped by turning its bus mastering off",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Turns the bus mastering of one function off, which stops all of its DMA. The
// bit is read back, and OS_EOK means it reads clear. Other command bits are
// kept.
static oserr_t
__PciStopFunctionDma(
    _In_ PciDevice_t* device)
{
    uint16_t settings;

    PciCriticalSectionEnter();
    settings = PciRead16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    if (settings == 0xFFFF) {
        PciCriticalSectionLeave();
        ERROR("__PciStopDma: command register of %u:%u:%u.%u could not be read",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
        return OS_EDEVFAULT;
    }

    PciWrite16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET,
        settings & (uint16_t)~PCI_COMMAND_BUSMASTER);
    settings = PciRead16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    PciCriticalSectionLeave();
    if (settings == 0xFFFF || (settings & PCI_COMMAND_BUSMASTER)) {
        ERROR("__PciStopDma: bus mastering of %u:%u:%u.%u is still on, command 0x%x",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, settings);
        return OS_EDEVFAULT;
    }

    NOTICE("__PciStopDma: %u:%u:%u.%u bus mastering off, its DMA is stopped",
        device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
    return OS_EOK;
}

// StopDma: the function is the host of a recovery group, which is its function
// group (see __PciDescribeDma). Turning bus mastering off on every member stops
// all DMA of the group. Nothing turns it on again but the bus control or the
// start stage of a later driver, and DMA recovery keeps a stopped host stopped
// until its devices are removed, so no later driver can bind a member: it may
// still hold the programming of the driver that ended. The MSI-X release
// restores only memory decoding and the INTx bit, never bus mastering.
// A group with a member that cannot be stopped is refused before anything is
// written. A member that keeps its bit does not end the stop, so as much DMA as
// possible is off when the error is returned. DMA recovery then tries the whole
// group again.
static oserr_t
__PciStopDma(
    _In_ void* context)
{
    PciDevice_t*            device = context;
    struct PciFunctionGroup group;
    oserr_t                 status;
    oserr_t                 memberStatus;

    // The root and a bridge are no member of a group with others, so the group
    // is only asked for after this check.
    status = __PciCheckCanStopDma(device);
    if (status != OS_EOK) {
        return status;
    }

    PciCriticalSectionEnter();
    status = __PciReadDmaGroup(
        device,
        PciHostIsTranslated(device->Host) ? DmDmaRouteKindTranslated : DmDmaRouteKindDirect,
        &group
    );
    PciCriticalSectionLeave();
    if (status != OS_EOK) {
        // The group was there when the route was registered, so a function no
        // longer answers. That may pass, and the stop is tried again.
        ERROR("__PciStopDma: function group of %u:%u:%u.%u could not be read (%u)",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);
        return OS_EDEVFAULT;
    }

    for (unsigned int i = 0; i < group.Count; i++) {
        status = __PciCheckCanStopDma(group.Members[i]);
        if (status != OS_EOK) {
            return status;
        }
    }

    for (unsigned int i = 0; i < group.Count; i++) {
        memberStatus = __PciStopFunctionDma(group.Members[i]);
        if (memberStatus != OS_EOK) {
            status = memberStatus;
        }
    }
    return status;
}

const DmDeviceBusOperations_t g_pciDeviceBusOperations = {
    .DescribeDma = __PciDescribeDma,
    .PrepareDma = __PciPrepareDma,
    .AddReference = __PciBusAddReference,
    .Release = __PciBusRelease,
    .Control = __PciBusControl,
    .AccessRegister = __PciBusAccessRegister,
    .StopDma = __PciStopDma,
    .DriverLost = __PciDriverLost
};

int
PciDeviceAllowsDriverBinding(
    _In_ const PciDevice_t* device)
{
    // Bridges are managed through their child bus. Functions with a handler
    // are already managed, so only the remaining devices need a generic driver.
    return !device->IsBridge && device->Handler == NULL;
}

// Tells whether a function asks the kernel for a message controller of its
// own. A host with a firmware node names one controller for all of its
// functions. A function whose requester ID a bridge may replace would get a
// controller for an ID that its messages do not carry. Such a function is
// not refused anything, it stays on its host's controller, so this is only
// traced. The bridge rule reads configuration space, so it runs in the PCI
// critical section.
static int
__PciAsksOwnInterruptController(
    _In_ PciDevice_t* device)
{
    PciDevice_t* bridge;
    oserr_t      status;
    int          type;

    if (device->Host->Firmware != NULL) {
        return 0;
    }

    PciCriticalSectionEnter();
    status = PciDeviceCheckBridges(device, &bridge, &type);
    PciCriticalSectionLeave();
    if (status != OS_EOK) {
        TRACE("__PciAsksOwnInterruptController: %u:%u:%u.%u stays on its host's controller, bridge "
            "%u:%u:%u.%u (PCI Express port type %i) may replace its requester ID",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, type);
        return 0;
    }
    return 1;
}

oserr_t
PciDeviceResolveInterruptController(
    _In_ PciDevice_t* device)
{
    InterruptMessageControllerIdentity_t query = {
        .Version      = 1,
        .Kind         = InterruptMessageControllerKindPciFunction,
        .FirmwareNode = device->Host->Identification.Segment,
        .RequesterId  = __PciRequesterId(device)
    };
    uuid_t  controllerId = device->Host->InterruptControllerId;
    uuid_t  functionControllerId;
    oserr_t status;

    if (__PciAsksOwnInterruptController(device)) {
        status = DeviceInterruptMessageControllerResolve(&query, &functionControllerId);
        if (status == OS_EOK) {
            controllerId = functionControllerId;
        } else if (status == OS_ENOTSUPPORTED) {
            TRACE("PciDeviceResolveInterruptController: %u:%u:%u.%u has no controller of its own, "
                "it uses controller %u of its host",
                device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
                controllerId);
        } else {
            ERROR("PciDeviceResolveInterruptController: DeviceInterruptMessageControllerResolve failed for "
                "%u:%u:%u.%u, requester %x (%u)",
                device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
                query.RequesterId, status);
            return status;
        }
    }

    // A driver reads the ID in a query, which runs in the PCI critical
    // section.
    PciCriticalSectionEnter();
    device->InterruptControllerId = controllerId;
    PciCriticalSectionLeave();
    return OS_EOK;
}
