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
 * Scan of the buses below a PCI host. Each bus, slot and function is probed
 * through configuration space. A function that answers gets a PciDevice_t, and
 * a bridge leads on to its secondary bus. Finding the hosts themselves is in
 * discovery.c and the discovery-*.c files.
 */

//#define __TRACE

#include <bus/pci/scan.h>
#include <bus/pci/host-private.h>
#include <bus/pci/device.h>
#include <bus/pci/function-handlers.h>
#include <bus/pci/bars.h>
#include <bus/pci/config.h>
#include <bus/pci/interrupts.h>
#include <bus/pci/isolation.h>
#include <bus/pci/strings.h>
#include <firmware/bindings/pci.h>
#include <ddk/devices/bus.h>
#include <os/syslog.h>
#include <stdlib.h>

#define DEVICE_IS_PCI_BRIDGE(device) ((device)->Header->Class == PCI_CLASS_BRIDGE && (device)->Header->Subclass == PCI_BRIDGE_SUBCLASS_PCI)

// VMware virtual machines show many PCI Express root ports with this vendor
// and device ID. The scan does not trace them, to keep the log readable.
#define VMWARE_VENDOR_ID           0x15AD
#define VMWARE_ROOT_PORT_DEVICE_ID 0x7A0

static oserr_t
__GetPciDeviceNativeHeader(
    _In_  PciDevice_t*        parent,
    _In_  int                bus,
    _In_  int                slot,
    _In_  int                function,
    _Out_ PciNativeHeader_t** headerOut)
{
    PciNativeHeader_t* nativeHeader;

    nativeHeader = (PciNativeHeader_t*)malloc(sizeof(PciNativeHeader_t));
    if (!nativeHeader) {
        ERROR("__GetPciDeviceNativeHeader: header allocation failed for %u:%i:%i.%i (%u)",
            parent->Host->Identification.Segment, bus, slot, function, OS_EOOM);
        return OS_EOOM;
    }

    // On success, the header stays allocated with the device.
    PciReadFunction(
        nativeHeader,
        parent->Host,
        (unsigned int)bus,
        (unsigned int)slot,
        (unsigned int)function
    );

    *headerOut = nativeHeader;
    return OS_EOK;
}

static int
__HasHostControllerBars(
    _In_ PciDevice_t* device)
{
    const struct FdtPciHost* firmware = device->Host->Firmware;

    if (firmware == NULL || !device->IsBridge) {
        return 0;
    }

    if (firmware->Type != FdtPciHostBcm2711 && firmware->Type != FdtPciHostBcm2712) {
        return 0;
    }
    
    return device->Bus == firmware->BusStart && device->Slot == 0 && device->Function == 0;
}

// Tells whether PciAssignHostBars may place one of the device's BARs. With
// assignable windows it places a BAR that is unassigned or outside them. On a
// complete ACPI host it may move any BAR, as only the look at the whole host
// tells which ones work.
static int
__HasBarsToPlace(
    _In_ PciDevice_t* device)
{
    if (device->Host->Resources.Policy == PciHostWindowsKeepAndFill) {
        return 1;
    }
    if (device->Host->Resources.Policy != PciHostWindowsAssignable) {
        return 0;
    }

    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        if (PciBarNeedsAddress(&device->Resources.Bars[i])) {
            return 1;
        }
    }
    return 0;
}

// A root port or a switch downstream port leads to a single link, and only
// device 0 can sit on a link. Configuration requests for the other device
// numbers still reach the device on some controllers, and the device answers
// them as if they were for device 0. Scanning them would list one device up
// to 32 times.
static int
__PciDevicesOnBus(
    _In_ PciDevice_t* parent)
{
    uint16_t capabilities;
    uint8_t  offset;
    int      type;

    type = PciReadExpressPortType(parent, &offset, &capabilities);
    if (type == PCI_EXPRESS_TYPE_ROOT_PORT || type == PCI_EXPRESS_TYPE_DOWNSTREAM_PORT) {
        return 1;
    }
    return PCI_DEVICES_PER_BUS;
}

// Checks that the link below a root port or a switch downstream port is up
// before anything is sent across it. Some controllers end a configuration
// request to a link that is down with a bus error instead of all ones. Other
// bridges have no link of their own and always pass.
static int
__PciLinkIsUp(
    _In_ PciDevice_t* bridge)
{
    PciHost_t* host = bridge->Host;
    uint16_t   capabilities;
    uint32_t   linkCapabilities;
    uint16_t   linkStatus;
    uint16_t   slotStatus;
    uint8_t    offset;
    int        type;
    int        up;

    type = PciReadExpressPortType(bridge, &offset, &capabilities);
    if (type != PCI_EXPRESS_TYPE_ROOT_PORT && type != PCI_EXPRESS_TYPE_DOWNSTREAM_PORT) {
        return 1;
    }

    if (offset > PCI_CONFIG_SPACE_SIZE - PCI_EXPRESS_LINK_REGISTERS_END) {
        WARNING("__PciLinkIsUp: PCIe capability of %u:%u:%u.%u at 0x%x is truncated",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, offset);
        return 0;
    }

    linkCapabilities = PciRead32(
        host,
        bridge->Bus,
        bridge->Slot,
        bridge->Function,
        offset + PCI_EXPRESS_LINK_CAPABILITIES_OFFSET
    );
    linkStatus = PciRead16(
        host,
        bridge->Bus,
        bridge->Slot,
        bridge->Function,
        offset + PCI_EXPRESS_LINK_STATUS_OFFSET
    );
    if (linkStatus == 0xFFFF) {
        WARNING("__PciLinkIsUp: link status of %u:%u:%u.%u could not be read",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
        return 0;
    }

    // Data Link Layer Link Active is the reliable answer, and every port that
    // supports hot-plug must report it. A port without it is trusted when it
    // has finished training and reports a link width.
    if (linkCapabilities != 0xFFFFFFFF && (linkCapabilities & PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING)) {
        up = (linkStatus & PCI_EXPRESS_LINK_DLL_ACTIVE) != 0;
    } else {
        up = !(linkStatus & PCI_EXPRESS_LINK_TRAINING) && (linkStatus & PCI_EXPRESS_LINK_WIDTH_MASK) != 0;
    }
    if (up) {
        return 1;
    }

    // An empty slot is normal, so it only gets a trace. A link that is down
    // while an adapter is present, or on a port without a slot, means the
    // device behind it was not powered up or did not train.
    if ((capabilities & PCI_EXPRESS_SLOT_IMPLEMENTED) &&
        offset <= PCI_CONFIG_SPACE_SIZE - PCI_EXPRESS_SLOT_REGISTERS_END) {
        slotStatus = PciRead16(
            host,
            bridge->Bus,
            bridge->Slot,
            bridge->Function,
            offset + PCI_EXPRESS_SLOT_STATUS_OFFSET
        );
        if (slotStatus != 0xFFFF && !(slotStatus & PCI_EXPRESS_SLOT_PRESENCE_DETECTED)) {
            TRACE("__PciLinkIsUp: slot of %u:%u:%u.%u is empty",
                host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
            return 0;
        }
    }
    WARNING("__PciLinkIsUp: link below %u:%u:%u.%u is down (link status 0x%x), the bus behind it is not scanned",
        host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, linkStatus);
    return 0;
}

// Scans the bus behind a bridge. A bridge whose link is down is left alone,
// unless the host reads all ones across such a link. The link is not checked
// then, because a port can report its link as down while a device answers
// behind it. QEMU q35 does this when it plugs PCI devices through ACPI.
// A bridge that firmware did not number is marked, and gets its numbers once
// the first pass over the host is done (see PciNumberPendingBridges).
static void
__PciScanSecondaryBus(
    _In_ PciDevice_t* bridge)
{
    uint32_t numbers;
    uint8_t  secondary;
    uint8_t  subordinate;

    if (bridge->BusNumbers == PciBridgeBusesUnavailable) {
        return;
    }

    if (bridge->Host->DownLinkRead == PciHostDownLinkUnknown && !__PciLinkIsUp(bridge)) {
        return;
    }

    numbers = PciRead32(
        bridge->Host,
        bridge->Bus,
        bridge->Slot,
        bridge->Function,
        PCI_BRIDGE_BUS_NUMBERS_OFFSET
    );
    if (numbers == 0xFFFFFFFF) {
        WARNING("__PciScanSecondaryBus: bus numbers of %u:%u:%u.%u could not be read",
            bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
        return;
    }
    secondary = (numbers >> PCI_BRIDGE_SECONDARY_BUS_SHIFT) & PCI_BRIDGE_BUS_NUMBER_MASK;
    subordinate = (numbers >> PCI_BRIDGE_SUBORDINATE_BUS_SHIFT) & PCI_BRIDGE_BUS_NUMBER_MASK;

    // Only a bridge with both numbers at 0 is taken as not numbered. Other
    // numbers that do not fit are firmware's, and PciCheckBus reports them.
    if (secondary == 0 && subordinate == 0) {
        TRACE("__PciScanSecondaryBus: %u:%u:%u.%u has no bus numbers yet",
            bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
        bridge->BusNumbers = PciBridgeBusesPending;
        return;
    }
    PciCheckBus(bridge, secondary);
}

// Prepares a new function on a host whose DMA passes an IOMMU. Each function
// there later gets a translated DMA domain, of its own or shared with the
// members of its function group, and two things must hold by then:
// 1. ACS must be on wherever the function or bridge supports it. Firmware
//    does not always set the ACS control bits, and without them DMA from a
//    function can reach another device without passing the IOMMU. A function
//    or bridge that is left without the bits is logged by PciDeviceEnableAcs.
//    PciDeviceGetFunctionGroup later refuses the functions below such a bridge,
//    and puts functions of one device without the bits into a group.
// 2. The function must send no DMA while its domain is created. Firmware may
//    leave bus mastering on, so it is cleared on every function that is not a
//    bridge. Its driver turns it on again once the domain exists. A bridge
//    only forwards the DMA of the devices below it, so it is left alone.
// Hosts with direct DMA skip this, so they keep the behaviour they had before
// IOMMU support.
static void
__PciPrepareTranslatedFunction(
    _In_ PciDevice_t* device)
{
    PciHost_t* host = device->Host;
    uint16_t   settings;
    oserr_t    status;

    // Each group of accesses that changes a register runs in the critical
    // section, as AML on its own thread may change the same register.
    PciCriticalSectionEnter();
    status = PciDeviceEnableAcs(device);
    PciCriticalSectionLeave();
    if (status != OS_EOK) {
        TRACE("__PciPrepareTranslatedFunction: ACS stays off on %u:%u:%u.%u (%u)",
            host->Identification.Segment, device->Bus, device->Slot, device->Function, status);
    }

    if (device->IsBridge) {
        return;
    }

    PciCriticalSectionEnter();
    settings = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    if (settings == 0xFFFF) {
        PciCriticalSectionLeave();
        WARNING("__PciPrepareTranslatedFunction: command register of %u:%u:%u.%u could not be read",
            host->Identification.Segment, device->Bus, device->Slot, device->Function);
        return;
    }
    PciWrite16(
        host,
        device->Bus,
        device->Slot,
        device->Function,
        PCI_COMMAND_OFFSET,
        settings & (uint16_t)~PCI_COMMAND_BUSMASTER
    );
    PciCriticalSectionLeave();
}

// Turns the expansion ROM of a function off, when firmware left it on. No Vali code
// reads a ROM, and its address is not recorded, so a new BAR could be placed over
// it. The address stays in the register. Linux does the same
// (pcibios_allocate_dev_resources, arch/x86/pci/i386.c).
static void
__PciDisableRom(
    _In_ PciDevice_t* device)
{
    PciHost_t* host = device->Host;
    size_t     offset;
    uint32_t   value;
    uint32_t   readback;

    switch (device->Header->HeaderType & PCI_HEADER_TYPE_MASK) {
        case PCI_HEADER_TYPE_NORMAL:
            offset = PCI_ROM_OFFSET;
            break;
        case PCI_HEADER_TYPE_BRIDGE:
            offset = PCI_BRIDGE_ROM_OFFSET;
            break;
        default:
            // The other header types have no such register.
            return;
    }

    PciCriticalSectionEnter();
    value = PciRead32(host, device->Bus, device->Slot, device->Function, offset);
    if (value == PCI_BAR_READ_FAILED || !(value & PCI_ROM_ENABLE)) {
        PciCriticalSectionLeave();
        return;
    }
    PciWrite32(host, device->Bus, device->Slot, device->Function, offset, value & ~PCI_ROM_ENABLE);
    readback = PciRead32(host, device->Bus, device->Slot, device->Function, offset);
    PciCriticalSectionLeave();

    if (readback & PCI_ROM_ENABLE) {
        WARNING("__PciDisableRom: expansion ROM of %u:%u:%u.%u stays on, register 0x%x",
            host->Identification.Segment, device->Bus, device->Slot, device->Function, readback);
        return;
    }
    DEBUG("PCI %u:%u:%u.%u expansion ROM turned off, register 0x%x",
        host->Identification.Segment, device->Bus, device->Slot, device->Function, value);
}

static oserr_t
__PciCheckFunction(
    _In_ PciDevice_t* parent,
    _In_ int         bus,
    _In_ int         slot,
    _In_ int         function)
{
    oserr_t      oserr;
    PciDevice_t* device;
    uint16_t    settings;
    uint16_t    pciSettings;
    BusDevice_t resources = { 0 };

    // A failed scan retries missing functions without probing live BARs again.
    device = PciFindDevice(parent->Host->Identification.Segment, bus, slot, function);
    if (device != NULL) {
        if (device->Parent == parent && device->IsBridge) {
            __PciScanSecondaryBus(device);
        }
        return OS_EOK;
    }

    device = calloc(1, sizeof(PciDevice_t));
    if (!device) {
        ERROR("__PciCheckFunction: device allocation failed for %u:%i:%i.%i (%u)",
            parent->Host->Identification.Segment, bus, slot, function, OS_EOOM);
        return OS_EOOM;
    }

    oserr = __GetPciDeviceNativeHeader(parent, bus, slot, function, &device->Header);
    if (oserr != OS_EOK) {
        free(device);
        return oserr;
    }

    device->Handler       = NULL;
    device->Attachment    = NULL;
    device->Parent        = parent;
    device->Host          = parent->Host;
    device->Bus           = bus;
    device->Slot          = slot;
    device->Function      = function;
    device->AcpiConform   = 0;
    device->InterruptLine = device->Header->InterruptLine;
    device->IsBridge      = DEVICE_IS_PCI_BRIDGE(device) ? 1 : 0;
    ELEMENT_INIT(&device->ListHeader, 0, device);
    ELEMENT_INIT(&device->ChildHeader, (uintptr_t)device->IsBridge, device);
    list_construct(&device->Children);

    // Suppress the repeated traces of VMware root ports.
    if (device->Header->VendorId != VMWARE_VENDOR_ID ||
        device->Header->DeviceId != VMWARE_ROOT_PORT_DEVICE_ID) {
        TRACE("__PciCheckFunction: [%x:%x:%x] %s", bus, slot, function,
              PciToString(device->Header->Class, device->Header->Subclass, device->Header->Interface));
    }

    // Disable INTx interrupts for devices outside the bridge and video classes.
    if ((device->Header->Class != PCI_CLASS_BRIDGE)
        && (device->Header->Class != PCI_CLASS_VIDEO)) {
        PciCriticalSectionEnter();
        pciSettings = PciRead16(device->Host, bus, slot, function, PCI_COMMAND_OFFSET);
        PciWrite16(device->Host, bus, slot, function, PCI_COMMAND_OFFSET, pciSettings | PCI_COMMAND_INTDISABLE);
        PciCriticalSectionLeave();
    }

    // Only a host whose root reports ACPI_PCI_DMA_TRANSLATED needs ACS and an
    // idle function before deviced creates the DMA domains.
    if (PciHostIsTranslated(device->Host)) {
        __PciPrepareTranslatedFunction(device);
    }

    // Only an ACPI host has a ROM that firmware may have left on.
    if (device->Host->AcpiRootId != 0) {
        __PciDisableRom(device);
    }

    device->Handler = PciFunctionHandlerFind(device);
    if (device->Handler != NULL && !device->IsBridge) {
        PciCriticalSectionEnter();
        settings = PciRead16(device->Host, bus, slot, function, PCI_COMMAND_OFFSET);
        settings &= ~PCI_COMMAND_BUSMASTER;
        PciWrite16(device->Host, bus, slot, function, PCI_COMMAND_OFFSET, settings | PCI_COMMAND_INTDISABLE);
        PciCriticalSectionLeave();
    }

    // Keep one probe result for every user of this function. Functions whose
    // drivers are blocked still appear in device listings and can be scanned for
    // child buses, but their I/O resources are not given to drivers.
    memset(&device->Resources, 0, sizeof(device->Resources));
    device->Resources.Firmware = device->Host->Firmware;
    resources.Bus = bus;
    resources.Slot = slot;
    resources.Function = function;
    resources.Base.Class = device->Header->Class;
    resources.Base.Subclass = device->Header->Subclass;

    // The BARs on the host root port are specific to the controller and are used
    // for inbound RAM, so we skip those. BARs on any other bridge are normal BARs,
    // and must be reserved when resources are assigned.
    if (!__HasHostControllerBars(device)) {
        PciProbeBars(device->Host, &resources, device->Header->HeaderType, device->Resources.Bars);
        PciDiagnoseBars(device->Host, &resources, device->Resources.Bars);
    }
    
    // A BAR that still needs an address is placed after the scan
    // (PciAssignHostBars), and the attachment is retried then, so it is not
    // tried now. RP1 on a BCM2712 host has all three BARs in that state after
    // the PCIe reset.
    if (device->Handler != NULL && !device->IsBridge && __HasBarsToPlace(device)) {
        TRACE("__PciCheckFunction: %u:%u:%u.%u attaches after its BARs are placed",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
        device->AttachmentStatus = OS_EBUSY;
    } else if (device->Handler != NULL && !device->IsBridge) {
        TRACE("__PciCheckFunction: attaching handler to %u:%u:%u.%u",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
        oserr = device->Handler->Attach(device, &device->Resources, &device->Attachment);
        device->AttachmentStatus = oserr;
        if (oserr != OS_EOK) {
            WARNING("__PciCheckFunction: function attachment failed for %u:%u:%u.%u (%u)",
                device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, oserr);
        }
    }

    // Add the device to the global list and its parent's child list.
    list_append(&g_pciDevices, &device->ListHeader);
    list_append(&parent->Children, &device->ChildHeader);

    if (DEVICE_IS_PCI_BRIDGE(device)) {
        // The bridge's secondary bus contains its child devices.
        __PciScanSecondaryBus(device);
    } else {
        PciResolveInterruptLineAndPin(parent, bus, slot, function, device);
    }
    return OS_EOK;
}

static void
__PciCheckDevice(
    _In_ PciDevice_t* parent,
    _In_ int         bus,
    _In_ int         slot)
{
    uint16_t vendorId;
    uint8_t  headerType;
    int      function = 0;
    oserr_t  status;

    // Probe function zero before checking the slot's other functions.
    vendorId = PciReadVendorId(
        parent->Host,
        (unsigned int)bus,
        (unsigned int)slot,
        (unsigned int)function
    );

    // A vendor ID of 0xFFFF indicates that the function is absent.
    if (vendorId == PCI_VENDOR_ID_NONE) {
        TRACE("__PciCheckDevice: skipping absent function %u:%i:%i.%i",
            parent->Host->Identification.Segment, bus, slot, function);
        return;
    }

    status = __PciCheckFunction(parent, bus, slot, function);
    if (status != OS_EOK) {
        __PciHostSetState(parent->Host, PciHostScanIncomplete, status);
    }

    // Header bit 7 must be set before probing functions 1 through 7.
    headerType = PciReadHeaderType(
        parent->Host,
        (unsigned int)bus,
        (unsigned int)slot,
        (unsigned int)function
    );
    if (headerType & PCI_HEADER_TYPE_MULTIFUNCTION) {
        for (function = 1; function < PCI_FUNCTIONS_PER_DEVICE; function++) {
            if (PciReadVendorId(parent->Host, bus, slot, function) == PCI_VENDOR_ID_NONE) {
                TRACE("__PciCheckDevice: skipping absent function %u:%i:%i.%i",
                    parent->Host->Identification.Segment, bus, slot, function);
                continue;
            }

            status = __PciCheckFunction(parent, bus, slot, function);
            if (status != OS_EOK) {
                __PciHostSetState(parent->Host, PciHostScanIncomplete, status);
            }
        }
    }
}

void
PciCheckBus(
    _In_ PciDevice_t* parent,
    _In_ int         bus)
{
    int device;
    int devices;

    if (parent == NULL) {
        WARNING("PciCheckBus: missing parent for bus %i", bus);
        return;
    }

    if (bus < parent->Host->Identification.BusStart || bus > parent->Host->Identification.BusEnd) {
        WARNING("PciCheckBus: bus %i is outside segment %u range %u-%u", bus,
            parent->Host->Identification.Segment, parent->Host->Identification.BusStart,
            parent->Host->Identification.BusEnd);
        return;
    }

    // Each bus belongs to one path through this host. Broken bridge routing
    // and legacy root aliases must not create cycles or duplicate functions.
    if (parent->Host->ScannedBuses[bus / 8] & (1U << (bus % 8))) {
        TRACE("PciCheckBus: skipping previously scanned segment %u bus %i",
            parent->Host->Identification.Segment, bus);
        return;
    }
    TRACE("PciCheckBus: segment=%u, bus=%i", parent->Host->Identification.Segment, bus);
    parent->Host->ScannedBuses[bus / 8] |= 1U << (bus % 8);

    // A PCI bus has 32 possible device slots, and a link has one.
    devices = __PciDevicesOnBus(parent);
    for (device = 0; device < devices; device++) {
        __PciCheckDevice(parent, bus, device);
    }
}

// Reads the secondary and subordinate bus numbers of a bridge function. Returns
// 0 when the numbers cannot be read, or are not set.
static int
__PciReadBridgeBusRange(
    _In_  PciDevice_t* bridge,
    _Out_ uint8_t*     secondaryOut,
    _Out_ uint8_t*     subordinateOut)
{
    uint32_t numbers;

    numbers = PciRead32(
        bridge->Host,
        bridge->Bus,
        bridge->Slot,
        bridge->Function,
        PCI_BRIDGE_BUS_NUMBERS_OFFSET
    );
    if (numbers == 0xFFFFFFFF) {
        return 0;
    }
    
    *secondaryOut = (numbers >> PCI_BRIDGE_SECONDARY_BUS_SHIFT) & PCI_BRIDGE_BUS_NUMBER_MASK;
    *subordinateOut = (numbers >> PCI_BRIDGE_SUBORDINATE_BUS_SHIFT) & PCI_BRIDGE_BUS_NUMBER_MASK;
    return *secondaryOut != 0 && *secondaryOut <= *subordinateOut;
}

static int
__PciIsParentBridge(
    _In_ PciDevice_t* candidate,
    _In_ PciDevice_t* device)
{
    PciDevice_t* iterator;

    for (iterator = device->Parent; iterator != NULL; iterator = iterator->Parent) {
        if (iterator == candidate) {
            return 1;
        }
    }
    return 0;
}

// A bus is taken when the scan has visited it, or when it falls inside the
// range of another bridge of the host. The bridges above the one being numbered
// are skipped, because the free buses have to come from their ranges.
static int
__PciBusTaken(
    _In_ PciDevice_t* bridge,
    _In_ unsigned int bus)
{
    PciHost_t*   host = bridge->Host;
    element_t*   element;
    PciDevice_t* other;
    uint8_t      secondary;
    uint8_t      subordinate;

    if (host->ScannedBuses[bus / 8] & (1U << (bus % 8))) {
        return 1;
    }

    _foreach(element, &g_pciDevices) {
        other = element->value;
        if (other == bridge || other->Host != host || !other->IsBridge || other->Header == NULL) {
            continue;
        }

        if (other->BusNumbers == PciBridgeBusesPending ||
            other->BusNumbers == PciBridgeBusesUnavailable ||
            __PciIsParentBridge(other, bridge)) {
            continue;
        }

        if (__PciReadBridgeBusRange(other, &secondary, &subordinate) &&
            bus >= secondary && bus <= subordinate) {
            return 1;
        }
    }
    return 0;
}

static PciDevice_t*
__PciNextPendingBridge(
    _In_ PciHost_t*   host,
    _In_ PciDevice_t* below)
{
    element_t*   element;
    PciDevice_t* device;

    _foreach(element, &g_pciDevices) {
        device = element->value;
        if (device->Host == host && device->BusNumbers == PciBridgeBusesPending &&
            (below == NULL || __PciIsParentBridge(below, device))) {
            return device;
        }
    }
    return NULL;
}

static PciDevice_t*
__PciNextSizingBridge(
    _In_ PciHost_t* host)
{
    element_t*   element;
    PciDevice_t* device;

    _foreach(element, &g_pciDevices) {
        device = element->value;
        if (device->Host == host && device->BusNumbers == PciBridgeBusesSizing) {
            return device;
        }
    }
    return NULL;
}

static int
__PciWriteBusNumbers(
    _In_ PciDevice_t* bridge,
    _In_ uint8_t      secondary,
    _In_ uint8_t      subordinate)
{
    PciHost_t* host = bridge->Host;
    uint32_t   numbers;
    uint32_t   readback;

    PciCriticalSectionEnter();
    numbers = PciRead32(
        host,
        bridge->Bus,
        bridge->Slot,
        bridge->Function,
        PCI_BRIDGE_BUS_NUMBERS_OFFSET
    );
    if (numbers == 0xFFFFFFFF) {
        PciCriticalSectionLeave();
        WARNING("__PciWriteBusNumbers: bus numbers of %u:%u:%u.%u could not be read",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
        return 0;
    }

    // Keep the secondary latency timer that shares the register.
    numbers &= PCI_BRIDGE_LATENCY_TIMER_MASK;
    numbers |= (uint32_t)(bridge->Bus & PCI_BRIDGE_BUS_NUMBER_MASK) << PCI_BRIDGE_PRIMARY_BUS_SHIFT;
    numbers |= (uint32_t)secondary << PCI_BRIDGE_SECONDARY_BUS_SHIFT;
    numbers |= (uint32_t)subordinate << PCI_BRIDGE_SUBORDINATE_BUS_SHIFT;
    PciWrite32(
        host,
        bridge->Bus,
        bridge->Slot,
        bridge->Function,
        PCI_BRIDGE_BUS_NUMBERS_OFFSET,
        numbers
    );

    readback = PciRead32(
        host,
        bridge->Bus,
        bridge->Slot,
        bridge->Function,
        PCI_BRIDGE_BUS_NUMBERS_OFFSET
    );
    PciCriticalSectionLeave();
    if ((readback & ~PCI_BRIDGE_LATENCY_TIMER_MASK) != (numbers & ~PCI_BRIDGE_LATENCY_TIMER_MASK)) {
        WARNING("__PciWriteBusNumbers: %u:%u:%u.%u rejected bus numbers %u->%u-%u (read back 0x%x)",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function,
            bridge->Bus, secondary, subordinate, readback);
        return 0;
    }
    return 1;
}

static void __PciNumberBridge(_In_ PciDevice_t* bridge);

// Finishes numbering the subtree below a bridge in PciBridgeBusesSizing, then
// shrinks its subordinate bus number to the highest bus used below it. If an
// allocation fails mid-scan, the wider range stays open for PciRecoverScan.
static void
__PciFinishBridge(
    _In_ PciDevice_t* bridge)
{
    PciHost_t*   host = bridge->Host;
    PciDevice_t* child;
    element_t*   element;
    uint8_t      secondary;
    uint8_t      end;
    uint8_t      childSecondary;
    uint8_t      childSubordinate;
    unsigned int highest;

    if (!__PciReadBridgeBusRange(bridge, &secondary, &end)) {
        WARNING("__PciFinishBridge: %u:%u:%u.%u lost its assigned bus range",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
        bridge->BusNumbers = PciBridgeBusesUnavailable;
        return;
    }

    _foreach(element, &bridge->Children) {
        child = element->value;
        if (child->BusNumbers == PciBridgeBusesSizing) {
            __PciFinishBridge(child);
            if (host->Status.State != PciHostReady) {
                return;
            }
        }
    }

    while (host->Status.State == PciHostReady &&
           (child = __PciNextPendingBridge(host, bridge)) != NULL) {
        __PciNumberBridge(child);
    }
    if (host->Status.State != PciHostReady) {
        return;
    }

    // The children's subordinate numbers already cover the bridges behind them.
    highest = secondary;
    _foreach(element, &bridge->Children) {
        child = element->value;
        if (child->IsBridge && child->Header != NULL &&
            __PciReadBridgeBusRange(child, &childSecondary, &childSubordinate) &&
            childSubordinate > highest) {
            highest = childSubordinate;
        }
    }
    
    if (highest != end) {
        if (!__PciWriteBusNumbers(bridge, secondary, (uint8_t)highest)) {
            bridge->BusNumbers = PciBridgeBusesUnavailable;
            return;
        }
    }
    bridge->BusNumbers = PciBridgeBusesAssigned;
}

// Gives a bridge that firmware did not number the lowest free bus behind its
// parent, scans that bus, numbers the bridges found there, and then shrinks
// its range to the buses it ended up using so that its siblings can use the rest.
static void
__PciNumberBridge(
    _In_ PciDevice_t* bridge)
{
    PciHost_t*   host = bridge->Host;
    unsigned int first;
    unsigned int last;
    unsigned int secondary;
    unsigned int end;
    uint8_t      parentSecondary;
    uint8_t      parentSubordinate;

    // The buses behind a bridge come after the bus it sits on, and stay inside
    // the range of its parent bridge, or the host when it sits on the root bus.
    first = bridge->Bus + 1;
    last = host->Identification.BusEnd;
    if (bridge->Parent != NULL && bridge->Parent->Header != NULL) {
        if (!__PciReadBridgeBusRange(bridge->Parent, &parentSecondary, &parentSubordinate)) {
            WARNING("__PciNumberBridge: parent of %u:%u:%u.%u has no bus range",
                host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
            bridge->BusNumbers = PciBridgeBusesUnavailable;
            return;
        }
        last = parentSubordinate;
    }

    if (first > last) {
        WARNING("__PciNumberBridge: no bus numbers left behind %u:%u:%u.%u (limit %u), the bus behind it is not scanned",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, last);
        bridge->BusNumbers = PciBridgeBusesUnavailable;
        return;
    }

    for (secondary = first; secondary <= last; secondary++) {
        if (!__PciBusTaken(bridge, secondary)) {
            break;
        }
    }
    if (secondary > last) {
        WARNING("__PciNumberBridge: no free bus for %u:%u:%u.%u in buses %u-%u, the bus behind it is not scanned",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, first, last);
        bridge->BusNumbers = PciBridgeBusesUnavailable;
        return;
    }

    // Hold every free bus that follows, so that bridges behind this one can be
    // numbered inside its range.
    end = secondary;
    while (end < last && !__PciBusTaken(bridge, end + 1)) {
        end++;
    }

    TRACE("__PciNumberBridge: %u:%u:%u.%u gets buses %u-%u",
        host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, secondary, end);
    if (!__PciWriteBusNumbers(bridge, (uint8_t)secondary, (uint8_t)end)) {
        bridge->BusNumbers = PciBridgeBusesUnavailable;
        return;
    }
    bridge->BusNumbers = PciBridgeBusesSizing;

    PciCheckBus(bridge, (int)secondary);
    __PciFinishBridge(bridge);
}

void
PciNumberPendingBridges(
    _In_ PciHost_t* host)
{
    PciDevice_t* bridge;

    if (host == NULL) {
        return;
    }

    while (host->Status.State == PciHostReady &&
           (bridge = __PciNextSizingBridge(host)) != NULL) {
        __PciFinishBridge(bridge);
    }

    while (host->Status.State == PciHostReady &&
           (bridge = __PciNextPendingBridge(host, NULL)) != NULL) {
        __PciNumberBridge(bridge);
    }
}

oserr_t
PciRecoverScan(
    _In_ PciHost_t* host)
{
    if (host->Status.State == PciHostRemoving) {
        WARNING("PciRecoverScan: host %u segment %u is being removed (%u)",
            host->Identification.HostId, host->Identification.Segment, OS_EBUSY);
        return OS_EBUSY;
    }
    if (host->Status.State != PciHostScanIncomplete) {
        return OS_EOK;
    }

    memset(host->ScannedBuses, 0, sizeof(host->ScannedBuses));
    __PciHostSetState(host, PciHostReady, OS_EOK);

#ifdef __OSCONFIG_HAS_LEGACY_PCI
    if (host->LegacyScan) {
        PciScanLegacyRoots(host);
    } else {
        PciCheckBus(host->RootDevice, host->Identification.BusStart);
    }
#else
    PciCheckBus(host->RootDevice, host->Identification.BusStart);
#endif
    PciNumberPendingBridges(host);
    return host->Status.Error;
}

#ifdef __OSCONFIG_HAS_LEGACY_PCI
void
PciScanLegacyRoots(
    _In_ PciHost_t* host)
{
    int function;

    TRACE("PciScanLegacyRoots: host=%u", host->Identification.HostId);

    if (!(PciReadHeaderType(host, 0, 0, 0) & PCI_HEADER_TYPE_MULTIFUNCTION)) {
        PciCheckBus(host->RootDevice, 0);
        return;
    }
    
    for (function = 0; function < PCI_FUNCTIONS_PER_DEVICE; function++) {
        if (PciReadVendorId(host, 0, 0, function) == PCI_VENDOR_ID_NONE) {
            TRACE("PciScanLegacyRoots: skipping absent function %u:0:0.%i",
                host->Identification.Segment, function);
            continue;
        }
        PciCheckBus(host->RootDevice, function);
    }
}
#endif
