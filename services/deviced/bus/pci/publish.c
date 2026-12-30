/**
 * MollenOS
 *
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

//#define __TRACE

#include <bus/pci/publish.h>
#include <bus/pci/host-private.h>
#include <bus/pci/device.h>
#include <bus/pci/function-handlers.h>
#include <bus/pci/discovery.h>
#include <bus/pci/interrupts.h>
#include <bus/pci/strings.h>
#include <bus/pci/acpi-node.h>
#include <bus/pci/power.h>
#include <core/dma.h>
#include <core/io.h>
#include <device-bus.h>
#include <drivers.h>
#include <firmware/bindings/pci.h>
#include <ddk/devices/bus.h>
#include <ddk/interrupts/bus.h>
#include <os/types/interrupt_controller.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>

#ifdef __OSCONFIG_HAS_LEGACY_PCI
// Fixed I/O ports of an IDE controller in legacy (compatibility) mode. Each
// channel has 8 command block ports and one control port (alternate status
// and device control). The programming interface byte of the PCI header has
// one mode bit per channel. A clear bit means the channel uses these fixed
// ports instead of its BARs.
//
// Only the control port itself is registered. The port after it (0x3F7 and
// 0x377) also belongs to the floppy controller, and 0x3F8 is COM1. A native
// mode control BAR is 4 ports long with the control port at offset 2, so a
// driver must not apply that offset to these legacy ports.
#define PCI_IDE_PRIMARY_COMMAND_PORT    0x1F0
#define PCI_IDE_PRIMARY_CONTROL_PORT    0x3F6
#define PCI_IDE_SECONDARY_COMMAND_PORT  0x170
#define PCI_IDE_SECONDARY_CONTROL_PORT  0x376
#define PCI_IDE_COMMAND_PORT_COUNT      8
#define PCI_IDE_CONTROL_PORT_COUNT      1

static void
__PciAddIdeChannelPorts(
    _InOut_ DeviceIo_t* spaces,
    _In_    size_t      base,
    _In_    size_t      control)
{
    DeviceIo_t io;
    oserr_t    status;

    // Use fixed legacy addresses only where the controller reported no BAR.
    if (spaces[0].Type == DeviceIoInvalid) {
        memset(&io, 0, sizeof(io));
        status = DeviceIoCreatePort(&io, base, PCI_IDE_COMMAND_PORT_COUNT);
        if (status != OS_EOK) {
            ERROR("__PciAddIdeChannelPorts: failed to create data ports at 0x%x (%u)",
                (unsigned)base, status);
        } else {
            spaces[0] = io;
        }
    }

    // Some controllers report one of the two entries but omit the other.
    if (spaces[1].Type == DeviceIoInvalid) {
        memset(&io, 0, sizeof(io));
        status = DeviceIoCreatePort(&io, control, PCI_IDE_CONTROL_PORT_COUNT);
        if (status != OS_EOK) {
            ERROR("__PciAddIdeChannelPorts: failed to create control ports at 0x%x (%u)",
                (unsigned)control, status);
        } else {
            spaces[1] = io;
        }
    }
}

static void
__PciAddLegacyIdePorts(
    _In_    const PciDevice_t* pciDevice,
    _InOut_ BusDevice_t*       device)
{
    // The host must expose port I/O directly to use fixed addresses.
    if (pciDevice->Host->IoResourcePolicy != PciIoResourcePorts) {
        return;
    }

    // Fixed IDE addresses apply only to IDE controllers.
    if (pciDevice->Header->Class != PCI_CLASS_STORAGE ||
        pciDevice->Header->Subclass != PCI_STORAGE_SUBCLASS_IDE) {
        return;
    }

    // Firmware may omit IDE BARs in legacy mode. A cleared mode bit means this
    // channel uses its fixed legacy addresses instead of native PCI mappings.
    if ((pciDevice->Header->Interface & PCI_IDE_PRIMARY_NATIVE_MODE) == 0) {
        __PciAddIdeChannelPorts(&device->IoSpaces[0], PCI_IDE_PRIMARY_COMMAND_PORT, PCI_IDE_PRIMARY_CONTROL_PORT);
    }

    // The second channel has its own mode bit and a different pair of ports.
    if ((pciDevice->Header->Interface & PCI_IDE_SECONDARY_NATIVE_MODE) == 0) {
        __PciAddIdeChannelPorts(&device->IoSpaces[2], PCI_IDE_SECONDARY_COMMAND_PORT, PCI_IDE_SECONDARY_CONTROL_PORT);
    }
}
#endif

// Packs the PCI class and subclass into the class identifier of the device
// manager: the class in bits 16 to 31 and the subclass in bits 0 to 15.
static unsigned int
__PciToDevClass(
    _In_ uint32_t class,
    _In_ uint32_t subClass)
{
    return ((class & 0xFFFF) << 16 | (subClass & 0xFFFF));
}

// Packs the PCI programming interface into the subclass identifier of the
// device manager: the interface in bits 16 to 31, and bits 0 to 15 zero.
static unsigned int
__PciToDevSubClass(
    _In_ uint32_t interface)
{
    return ((interface & 0xFFFF) << 16 | 0);
}

// Tells whether one of the drivers of the system takes a function. The list of drivers is
// complete here. It is made from the ramdisk in a job that runs to its end before the job
// that starts the buses (DmDriversInitialize).
static int
__HasMatchingDriver(
    _In_ const BusDevice_t* device)
{
    struct DriverIdentification identification = {
        .Kind = DriverIdentityBus,
        .VendorId = device->Base.VendorId,
        .ProductId = device->Base.ProductId,
        .Class = device->Base.Class,
        .Subclass = device->Base.Subclass
    };

    return DmDriverAnyMatches(&identification);
}

// Switches a function on when a driver takes it. A function that no driver takes stays in
// the power state it has. On an error the function must get no driver.
static oserr_t
__SwitchOnForDriver(
    _In_ PciDevice_t*       pciDevice,
    _In_ const BusDevice_t* device)
{
    if (!PciDeviceAllowsDriverBinding(pciDevice) || !__HasMatchingDriver(device)) {
        return OS_EOK;
    }
    return PciPowerOn(pciDevice);
}

static oserr_t
__PublishPciDevice(
    _In_ PciDevice_t* pciDevice)
{
    DmDeviceRegistration_t registration = {
        .Kind = DmDeviceDescriptionBus,
        .Bus = {
            .Operations = &g_pciDeviceBusOperations,
            .Context = pciDevice
        }
    };

    BusDevice_t* device;
    int          allowBinding;
    oserr_t      status;

    TRACE("__PublishPciDevice(%u:%u:%u.%u)", pciDevice->Host->Identification.Segment,
        pciDevice->Bus, pciDevice->Slot, pciDevice->Function);

    device = malloc(sizeof(BusDevice_t));
    if (device == NULL) {
        ERROR("__PublishPciDevice: failed to allocate description for %u:%u:%u.%u (%u)",
            pciDevice->Host->Identification.Segment,
            pciDevice->Bus, pciDevice->Slot, pciDevice->Function, OS_EOOM);
        return OS_EOOM;
    }

    memset(device, 0, sizeof(BusDevice_t));
    device->Base.Id       = UUID_INVALID;
    device->Base.ParentId = pciDevice->Parent->DeviceId;
    device->Base.Kind     = DeviceDescriptionBus;
    device->Base.Length   = sizeof(BusDevice_t);

    device->Base.VendorId  = pciDevice->Header->VendorId;
    device->Base.ProductId = pciDevice->Header->DeviceId;
    device->Base.Class     = __PciToDevClass(pciDevice->Header->Class, pciDevice->Header->Subclass);
    device->Base.Subclass  = __PciToDevSubClass(pciDevice->Header->Interface);
    device->Base.Identification.Description = strdup(
        PciToString(
            pciDevice->Header->Class,
            pciDevice->Header->Subclass,
            pciDevice->Header->Interface
        )
    );

    device->Type     = BusTypePci;
    device->Segment  = (unsigned int)pciDevice->Host->Identification.Segment;
    device->Bus      = pciDevice->Bus;
    device->Slot     = pciDevice->Slot;
    device->Function = pciDevice->Function;

    device->InterruptLine        = pciDevice->InterruptLine;
    device->InterruptPin         = (int)pciDevice->Header->InterruptPin;
    device->InterruptAcpiConform = pciDevice->AcpiConform;

    // The registry frees the description string. PciToString returns static text.
    if (device->Base.Identification.Description == NULL) {
        ERROR("__PublishPciDevice: failed to copy name for %u:%u:%u.%u (%u)",
            pciDevice->Host->Identification.Segment,
            pciDevice->Bus, pciDevice->Slot, pciDevice->Function, OS_EOOM);
        free(device);
        return OS_EOOM;
    }

    if (PciDeviceAllowsDriverBinding(pciDevice)) {
        // Expose BAR mappings for devices that can bind generic drivers.
        // Bridges and devices with bus handlers manage their resources separately.
        PciRegisterBars(pciDevice->Host, device, pciDevice->Resources.Bars);

        // The kernel can refuse a new address. This comes before the IDE ports,
        // which fill the entries of BARs without a resource.
        PciRefuseUnregisteredBars(pciDevice, device->IoSpaces);

#ifdef __OSCONFIG_HAS_LEGACY_PCI
        __PciAddLegacyIdePorts(pciDevice, device);
#endif
    }

    // The driver of the function may use its ACPI node as soon as it starts. The
    // lookup waits for the AML thread, and no lock is held here.
    PciAcpiNodeFind(pciDevice);

    // Keep the I/O handles in the PCI inventory if registration fails, so host
    // cleanup can retry releasing them before freeing the PCI inventory entry.
    memcpy(pciDevice->PublishedIo, device->IoSpaces, sizeof(pciDevice->PublishedIo));

    // The registry does not know the function yet, so no driver can use it before it is
    // switched on. The BARs have their final addresses, which are written again then.
    // An error is logged there, and it costs this function its driver.
    status = __SwitchOnForDriver(pciDevice, device);
    allowBinding = status == OS_EOK && PciDeviceAllowsDriverBinding(pciDevice);
    if (status != OS_EOK && pciDevice->Host->Status.State == PciHostConfigurationUnknown) {
        ERROR("__PublishPciDevice: host %u stops, the registers of %u:%u:%u.%u could not be put back (%u)",
            pciDevice->Host->Identification.HostId, pciDevice->Host->Identification.Segment,
            pciDevice->Bus, pciDevice->Slot, pciDevice->Function, pciDevice->Host->Status.Error);
        free(device->Base.Identification.Description);
        free(device);
        return pciDevice->Host->Status.Error;
    }

    registration.Description = &device->Base;
    status = DmPublicationAdd(
        &pciDevice->Host->Publication.Group,
        &registration,
        allowBinding,
        &pciDevice->DeviceId
    );

    // The registry frees registered descriptions. Host cleanup releases I/O
    // handles even when registration fails.
    if (status != OS_EOK) {
        ERROR("__PublishPciDevice: DmPublicationAdd failed for %u:%u:%u.%u (%u)",
            pciDevice->Host->Identification.Segment,
            pciDevice->Bus, pciDevice->Slot, pciDevice->Function, status);
        free(device->Base.Identification.Description);
        free(device);
        return status;
    }

    return OS_EOK;
}

static oserr_t
__PublishPciRoot(
    _In_ PciDevice_t* root)
{
    DmDeviceRegistration_t registration = { .Kind = DmDeviceDescriptionGeneric };
    Device_t               description = { .Kind = DeviceDescriptionBase, .Length = sizeof(Device_t) };
    oserr_t                status;

    registration.Description = &description;
    status = DmPublicationAddCopy(
        &root->Host->Publication.Group,
        &registration,
        "PCI host",
        0,
        &root->DeviceId
    );
    if (status != OS_EOK) {
        ERROR("__PublishPciRoot: publication failed for host %u segment %u (%u)",
            root->Host->Identification.HostId, root->Host->Identification.Segment, status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__PciRetryAttachments(
    _In_ PciDevice_t* device)
{
    struct DmStartupResult result;
    oserr_t                status;

    // A handler turns the memory decoding of its function on itself. That must
    // not happen while a memory BAR has no address, so the function stays
    // without an attachment. The host and its other functions go on.
    __DmStartupFromStatus(device->AttachmentStatus, &result);
    if (result.Outcome == DmStartupRetry && PciFunctionHasUnplacedBar(device->Resources.Bars, 0)) {
        ERROR("__PciRetryAttachments: %u:%u:%u.%u is not attached, a memory BAR has no address",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
        device->AttachmentStatus = OS_ENOTSUPPORTED;
        result.Outcome = DmStartupFailed;
    }

    if (result.Outcome == DmStartupRetry) {
        status = device->Handler->Attach(device, &device->Resources, &device->Attachment);
        device->AttachmentStatus = status;
        
        __DmStartupFromStatus(status, &result);
        if (result.Outcome == DmStartupRetry) {
            TRACE("__PciRetryAttachments: Attach pending for %u:%u:%u.%u (%u)",
                device->Host->Identification.Segment,
                device->Bus, device->Slot, device->Function, status);
            return status;
        }
        if (status != OS_EOK) {
            ERROR("__PciRetryAttachments: Attach failed for %u:%u:%u.%u (%u)",
                device->Host->Identification.Segment,
                device->Bus, device->Slot, device->Function, status);
        }
    }

    foreach (element, &device->Children) {
        status = __PciRetryAttachments(element->value);
        if (status != OS_EOK) {
            return status;
        }
    }

    return OS_EOK;
}

static oserr_t
__PciStagePublication(
    _In_ PciDevice_t* device)
{
    oserr_t status;

    // Publish parents first so each child can refer to an assigned parent ID.
    if (device->Parent == NULL) {
        status = __PublishPciRoot(device);
    } else {
        status = __PublishPciDevice(device);
    }
    if (status != OS_EOK) {
        return status;
    }

    // Functions with their own bus add children to the same group. Ordinary
    // endpoints have no attachment and need no extra descriptions.
    if (device->Attachment != NULL && device->Handler->Publish != NULL) {
        status = device->Handler->Publish(
            device->Attachment,
            device,
            &device->Host->Publication.Group
        );

        // The caller removes the entire partial group if any attachment fails.
        if (status != OS_EOK) {
            ERROR("__PciStagePublication: handler Publish failed for %u:%u:%u.%u (%u)",
                device->Host->Identification.Segment,
                device->Bus, device->Slot, device->Function, status);
            return status;
        }
    }

    foreach (element, &device->Children) {
        status = __PciStagePublication(element->value);

        // No drivers may start while part of the host's tree is missing.
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

static oserr_t
__PciReleasePublishedIo(
    _In_ PciDevice_t* device)
{
    oserr_t status;

    // The publication group must be removed before releasing I/O handles.
    // Release children before their parent.
    foreach (element, &device->Children) {
        status = __PciReleasePublishedIo(element->value);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = DmIoDestroy(device->PublishedIo, PCI_BAR_COUNT);
    if (status != OS_EOK) {
        WARNING("__PciReleasePublishedIo: I/O cleanup incomplete for device %u at %u:%u:%u.%u (%u)",
            device->DeviceId, device->Host->Identification.Segment,
            device->Bus, device->Slot, device->Function, status);
        return status;
    }
    return OS_EOK;
}

// Ends the controllers of a tree that is no longer published, and frees its ACPI
// nodes. Stops at the first controller record that is still in use, and a retry goes
// on from there.
static oserr_t
__PciRemoveAcpiNodes(
    _In_ PciDevice_t* device)
{
    oserr_t status;

    foreach (element, &device->Children) {
        status = __PciRemoveAcpiNodes(element->value);
        if (status != OS_EOK) {
            return status;
        }
    }
    return PciAcpiNodeRemove(device);
}

// Runs the PrepareHardware callback of one function. DmDmaBeginHostStart takes
// the DMA lock and refuses a host that must stay stopped. The function is the
// DMA host of the devices behind it.
// The DMA lock is taken before the PCI critical section, as everywhere: a
// request that turns DMA on, a DMA bind and a DMA stop hold the DMA lock when
// they enter the section. With the other order here, this job and one of those
// could each hold the lock that the other one waits for.
static void
__PciPrepareAttachment(
    _In_  PciDevice_t*            device,
    _Out_ struct DmStartupResult* result)
{
    oserr_t status;

    status = DmDmaBeginHostStart(device->DeviceId);
    if (status != OS_EOK) {
        WARNING("__PciPrepareAttachment: device %u host DMA admission failed (%u)", device->DeviceId, status);
        __DmStartupFromStatus(status, result);
        return;
    }

    PciCriticalSectionEnter();
    device->Handler->PrepareHardware(device->Attachment, result);
    PciCriticalSectionLeave();
    DmDmaEndHostStart();
}

static void
__PciPrepareHardware(
    _In_  PciDevice_t*            device,
    _Out_ struct DmStartupResult* result)
{
    if (device->Attachment != NULL && device->Handler->PrepareHardware != NULL) {
        __PciPrepareAttachment(device, result);
        if (result->Outcome != DmStartupComplete) {
            ERROR("__PciPrepareHardware: device %u at %u:%u:%u.%u not ready (%u); descriptions kept",
                device->DeviceId, device->Host->Identification.Segment,
                device->Bus, device->Slot, device->Function, result->Status);
            return;
        }
    }

    foreach (element, &device->Children) {
        __PciPrepareHardware(element->value, result);
        if (result->Outcome != DmStartupComplete) {
            return;
        }
    }
    __DmStartupFromStatus(OS_EOK, result);
}

static int
__PciHasInterruptReservation(
    _In_ const PciDevice_t* device)
{
    // Interrupt reservations need the PCI callbacks and resources during cleanup.
    // Any active reservation keeps the whole host published.
    if (device->Msi.Stage != PciMsiUnused || device->Msix != NULL) {
        return 1;
    }

    foreach (element, &device->Children) {
        if (__PciHasInterruptReservation(element->value)) {
            return 1;
        }
    }
    return 0;
}

static oserr_t
__PciPrepareAttachmentRemoval(
    _In_ PciDevice_t* device)
{
    oserr_t status;

    TRACE("__PciPrepareAttachmentRemoval(device=%u, bus=%u, slot=%u, function=%u)",
          device->DeviceId, device->Bus, device->Slot, device->Function);
    if (device->Attachment != NULL && device->Handler->PrepareRemoval != NULL) {
        status = device->Handler->PrepareRemoval(device->Attachment);
        if (status != OS_EOK) {
            WARNING("__PciPrepareAttachmentRemoval: PrepareRemoval failed for device %u at %u:%u:%u.%u (%u)",
                device->DeviceId, device->Host->Identification.Segment,
                device->Bus, device->Slot, device->Function, status);
            return status;
        }
    }
    foreach (element, &device->Children) {
        status = __PciPrepareAttachmentRemoval(element->value);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
PciUnpublishDevice(
    _In_ PciDevice_t* device)
{
    struct PciPublication* publication = &device->Host->Publication;
    oserr_t                status;

    TRACE("PciUnpublishDevice(host=%u)", device->Host->Identification.HostId);

    // A host shares one publication group with its attachments. Removing just
    // one subtree would leave the group's saved IDs pointing at freed objects.
    if (device->Parent != NULL) {
        WARNING("PciUnpublishDevice: device %u at %u:%u:%u.%u is not a host root (%u)",
            device->DeviceId, device->Host->Identification.Segment,
            device->Bus, device->Slot, device->Function, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // Interrupt cleanup must finish before removing PCI callbacks or BAR mappings.
    // Leave the host published when cleanup still needs to be retried.
    PciCriticalSectionEnter();
    if (__PciHasInterruptReservation(device)) {
        PciCriticalSectionLeave();
        WARNING("PciUnpublishDevice: host %u segment %u has active interrupt reservations (%u)",
            device->Host->Identification.HostId, device->Host->Identification.Segment, OS_EBUSY);
        return OS_EBUSY;
    }
    status = __PciPrepareAttachmentRemoval(device);
    PciCriticalSectionLeave();
    if (status != OS_EOK) {
        return status;
    }

    // A kernel interrupt allocation made before PCI reservation has no PCI resources.
    // It can still be released after this publication is removed.
    publication->Cleanup = PciPublicationCleanupPending;
    status = DmPublicationRemove(&publication->Group);
    // Keep I/O resources until every device entry has finished its release callback.
    if (status != OS_EOK) {
        WARNING("PciUnpublishDevice: publication removal incomplete for host %u segment %u (%u)",
            device->Host->Identification.HostId, device->Host->Identification.Segment, status);
        return status;
    }

    status = __PciRemoveAcpiNodes(device);
    if (status != OS_EOK) {
        return status;
    }

    status = __PciReleasePublishedIo(device);
    if (status != OS_EOK) {
        return status;
    }

    // Both the registry entries and I/O handles have been removed, so a failed
    // host may start again. Unknown configuration stays until host teardown.
    publication->Cleanup = PciPublicationClean;
    if (device->Host->Status.State == PciHostFailed) {
        __PciHostSetState(device->Host, PciHostReady, OS_EOK);
    }
    return OS_EOK;
}

// Step 1. Refuses a host that is being removed, a host whose scan failed and
// a device that is not the host root. Returns nonzero to go on, or zero with
// result filled in.
static int
__PciPublishCheckHost(
    _In_  PciDevice_t*            device,
    _Out_ struct DmStartupResult* result)
{
    if (device->Host->Status.State == PciHostRemoving) {
        TRACE("__PciPublishCheckHost: host %u segment %u removal pending (%u)",
            device->Host->Identification.HostId, device->Host->Identification.Segment, OS_EBUSY);
        __DmStartupRetryResult(OS_EBUSY, result);
        return 0;
    }
    if (device->Host->Status.State == PciHostScanIncomplete) {
        ERROR("__PciPublishCheckHost: scan failed for host %u segment %u (%u)",
            device->Host->Identification.HostId, device->Host->Identification.Segment,
            device->Host->Status.Error);
        __DmStartupFromStatus(device->Host->Status.Error, result);
        return 0;
    }

    // Publication must cover the whole host before any driver can start.
    if (device->Parent != NULL) {
        WARNING("__PciPublishCheckHost: device %u at %u:%u:%u.%u is not a host root (%u)",
            device->DeviceId, device->Host->Identification.Segment,
            device->Bus, device->Slot, device->Function, OS_EINVALPARAMS);
        __DmStartupFromStatus(OS_EINVALPARAMS, result);
        return 0;
    }
    return 1;
}

// Step 3. Registers the complete host in a collecting group: BAR assignment,
// attachments, the descriptions, then the end of the group. If adding a
// description fails, the partial group is removed. Returns nonzero to go on,
// or zero with result filled in.
static int
__PciPublishRegister(
    _In_  PciDevice_t*            device,
    _Out_ struct DmStartupResult* result)
{
    struct PciPublication*     publication = &device->Host->Publication;
    struct DmPublicationGroup* group = &publication->Group;
    oserr_t                    status;
    oserr_t                    cleanup;

    status = PciAssignHostBars(device);
    if (status != OS_EOK) {
        __DmStartupFromStatus(status, result);
        return 0;
    }

    // Finish attaching children before adding their descriptions to the group.
    status = __PciRetryAttachments(device);
    if (status != OS_EOK) {
        __DmStartupFromStatus(status, result);
        return 0;
    }

    status = __PciStagePublication(device);
    if (status != OS_EOK) {
        // Removal preparation may fail before DmPublicationRemove runs.
        // Mark cleanup pending so a retry removes the partial tree first.
        publication->Cleanup = PciPublicationCleanupPending;

        cleanup = PciUnpublishDevice(device);
        if (cleanup != OS_EOK) {
            __DmStartupRetryResult(cleanup, result);
            return 0;
        }

        __DmStartupFromStatus(status, result);
        return 0;
    }

    status = DmPublicationFinish(group);
    if (status != OS_EOK) {
        ERROR("__PciPublishRegister: DmPublicationFinish failed for host %u segment %u (%u)",
            device->Host->Identification.HostId, device->Host->Identification.Segment, status);
        __DmStartupFromStatus(status, result);
        return 0;
    }
    return 1;
}

// Finds the message interrupt controller of every function below device that
// a driver may bind and that has none yet. A function that already has one
// keeps it, so a retry of the publication does not ask again. Bridges and
// functions with a handler get no controller. Stops at the first error.
static oserr_t
__PciResolveFunctionControllers(
    _In_ PciDevice_t* device)
{
    PciDevice_t* child;
    oserr_t      status;

    foreach (element, &device->Children) {
        child = element->value;
        if (PciDeviceAllowsDriverBinding(child) && child->InterruptControllerId == UUID_INVALID) {
            status = PciDeviceResolveInterruptController(child);
            if (status != OS_EOK) {
                return status;
            }
        }

        status = __PciResolveFunctionControllers(child);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

// Step 5. Finds the message interrupt controllers, when the platform supports
// message interrupts: the one of the host, once, then the one of each
// function. A function uses the host's controller unless it gets its own
// (PciDeviceResolveInterruptController). This runs before hardware
// preparation and before driver binding, so the ID of a function is known
// before a driver can ask for it. A controller that has not registered yet
// asks for a retry. Returns nonzero to go on, or zero with result filled in.
static int
__PciPublishResolveController(
    _In_  PciDevice_t*            device,
    _Out_ struct DmStartupResult* result)
{
    oserr_t status;

    InterruptMessageControllerIdentity_t query = {
        .Version = 1,
        .Kind = InterruptMessageControllerKindPlatform
    };

    if (device->Host->InterruptControllerId == UUID_INVALID && PciIsMsiAvailable()) {
        if (device->Host->Firmware != NULL) {
            query.Kind = InterruptMessageControllerKindDeviceTree;
            query.FirmwareNode = device->Host->Firmware->NodeOffset;
        }

        status = DeviceInterruptMessageControllerResolve(
            &query,
            &device->Host->InterruptControllerId
        );
        if (status != OS_EOK && status != OS_ENOTSUPPORTED) {
            // A supported interrupt controller may not have registered yet.
            if (status == OS_ENOENT) {
                TRACE("__PciPublishResolveController: interrupt controller pending for host %u segment %u (%u)",
                    device->Host->Identification.HostId, device->Host->Identification.Segment, status);
                __DmStartupRetryResult(status, result);
                return 0;
            }
            ERROR("__PciPublishResolveController: DeviceInterruptMessageControllerResolve failed for host %u segment %u (%u)",
                device->Host->Identification.HostId, device->Host->Identification.Segment, status);
            __DmStartupFromStatus(status, result);
            return 0;
        }
    }

    if (!PciIsMsiAvailable()) {
        return 1;
    }

    // A failed function is handled like a failed host above. The function
    // that failed has already logged the error.
    status = __PciResolveFunctionControllers(device);
    if (status == OS_ENOENT) {
        TRACE("__PciPublishResolveController: function interrupt controller pending for host %u segment %u (%u)",
            device->Host->Identification.HostId, device->Host->Identification.Segment, status);
        __DmStartupRetryResult(status, result);
        return 0;
    }
    if (status != OS_EOK) {
        ERROR("__PciPublishResolveController: function interrupt controllers failed for host %u segment %u (%u)",
            device->Host->Identification.HostId, device->Host->Identification.Segment, status);
        __DmStartupFromStatus(status, result);
        return 0;
    }
    return 1;
}

// Publishes one PCI host. The steps:
// 1. check the host and the device,
// 2. finish removing an old group, so a new attempt starts empty,
// 3. register the complete host, when the group still collects,
// 4. register the DMA routes, before any driver can bind,
// 5. find the message interrupt controllers of the host and its functions,
//    which hardware preparation and the drivers need,
// 6. prepare shared hardware, against the same descriptions on a retry,
// 7. enable driver binding, only once every attachment of the host is ready.
// A step that stops fills in result. A later call retries from step 1.
void
PciPublishDevice(
    _In_  PciDevice_t*            device,
    _Out_ struct DmStartupResult* result)
{
    struct PciPublication*     publication = &device->Host->Publication;
    struct DmPublicationGroup* group = &publication->Group;
    oserr_t                    status;

    TRACE("PciPublishDevice(host=%u)", device->Host->Identification.HostId);

    if (!__PciPublishCheckHost(device, result)) {
        return;
    }

    // Finish removing the old group before adding descriptions for a new attempt.
    if (publication->Cleanup == PciPublicationCleanupPending) {
        status = PciUnpublishDevice(device);
        if (status != OS_EOK) {
            __DmStartupRetryResult(status, result);
            return;
        }
    }

    // Register the complete host before preparing shared hardware. Hardware
    // preparation failures leave the descriptions registered so a retry can
    // use the same IDs.
    if (group->State == DmPublicationCollecting) {
        if (!__PciPublishRegister(device, result)) {
            return;
        }
    }

    status = DmPublicationPrepareDma(group);
    if (status != OS_EOK) {
        ERROR("PciPublishDevice: DMA publication failed for root %u: %u", device->DeviceId, status);
        __DmStartupFromStatus(status, result);
        return;
    }

    if (!__PciPublishResolveController(device, result)) {
        return;
    }

    // Retry hardware preparation against the same descriptions. No new drivers
    // may bind until every attachment in this host is ready.
    __PciPrepareHardware(device, result);
    if (result->Outcome != DmStartupComplete) {
        return;
    }

    status = DmPublicationEnableBinding(group);
    if (status != OS_EOK) {
        ERROR("PciPublishDevice: DmPublicationEnableBinding failed for host %u segment %u (%u)",
            device->Host->Identification.HostId, device->Host->Identification.Segment, status);
        __DmStartupFromStatus(status, result);
        return;
    }
    __DmStartupFromStatus(OS_EOK, result);
}
