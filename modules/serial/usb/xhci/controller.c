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
 */

//#define __TRACE

#include <ddk/devices/acpi.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/io.h>
#include <os/syslog.h>
#include <os/device.h>
#include <os/handle.h>
#include <os/shm.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include "xhci.h"

// The _HID of the DWC_usb31 host controller of Snapdragon X2 Elite laptops.
// It binds through its _CID PNP0D15 and runs the plain xHCI path. For this
// _HID only, the driver logs two DWC3 identity registers once, read only.
#define XHCI_ACPI_HID_QUALCOMM_DWC3 "QCOM0FEE"

irqstatus_t OnFastInterrupt(InterruptFunctionTable_t*, InterruptResourceTable_t*);

/**
 * @brief Returns the ACPI description of a device that the ACPI device bus
 * published, or NULL for any other kind of device (PCI, Device Tree).
 */
static const AcpiDevice_t*
__AcpiDescription(
    _In_ const Device_t* device)
{
    const AcpiDevice_t* acpi = (const AcpiDevice_t*)device;

    if (device->Length != sizeof(AcpiDevice_t) || !AcpiDeviceValidate(acpi)) {
        return NULL;
    }
    return acpi;
}

/**
 * @brief Logs what the driver is about to read on a controller that ACPI
 * describes, before the first register read.
 *
 * The block of such a controller only answers when firmware left its clocks
 * on, and a read of a block without clocks can stop the machine without any
 * further log line. The first line names the device and its register base, so
 * a hang right after it points at the block. For the Qualcomm DWC3 host, the
 * DWC3 identity registers are then read once and logged. Their values change
 * nothing: the controller is run as a plain xHCI controller (D25 of
 * docs/acpi-device-bus-design.md).
 */
static void
__AcpiAnnounce(
    _In_ XhciController_t*   controller,
    _In_ const AcpiDevice_t* acpi)
{
    oserr_t status;

    DEBUG("XHCI %u: %s registers at 0x%llx (0x%zx bytes), reading them now",
          acpi->Base.Id, acpi->Path,
          (unsigned long long)controller->RegisterIo.Access.Memory.PhysicalBase,
          controller->RegisterIo.Access.Memory.Length);

    // Ids starts with the _HID. A _CID with the same name does not count.
    if (strcmp(acpi->Ids, XHCI_ACPI_HID_QUALCOMM_DWC3) != 0) {
        return;
    }

    status = Dwc3LogIdentity(acpi->Base.Id, &controller->RegisterIo);
    if (status != OS_EOK) {
        DEBUG("XHCI %u: the register range is too short for the DWC3 registers, they are not read",
              acpi->Base.Id);
    }
}

oserr_t
XhciHalt(
        _In_ XhciController_t* controller)
{
    reg32_t command;
    int     fault;

    TRACE("XhciHalt()");
    command = READ_VOLATILE(controller->OpRegisters->UsbCommand);
    command &= ~(XHCI_OP_USBCMD_RUN | XHCI_OP_USBCMD_INTERRUPTER);
    WRITE_VOLATILE(controller->OpRegisters->UsbCommand, command);

    fault = 1;
    for (unsigned int attempt = 0; attempt < 250; attempt++) {
        if ((READ_VOLATILE(controller->OpRegisters->UsbStatus) & XHCI_OP_USBSTS_HALTED) != 0) {
            fault = 0;
            break;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = 10 * NSEC_PER_MSEC }, NULL);
    }
    return fault ? OS_ETIMEOUT : OS_EOK;
}

oserr_t
XhciReset(
        _In_ XhciController_t* controller)
{
    reg32_t command;
    int     fault;

    TRACE("XhciReset()");
    if (controller->OpRegisters != NULL && XhciHalt(controller) != OS_EOK) {
        return OS_ETIMEOUT;
    }

    command = READ_VOLATILE(controller->OpRegisters->UsbCommand);
    command |= XHCI_OP_USBCMD_HCRESET;
    WRITE_VOLATILE(controller->OpRegisters->UsbCommand, command);

    fault = 1;
    for (unsigned int attempt = 0; attempt < 250; attempt++) {
        if ((READ_VOLATILE(controller->OpRegisters->UsbCommand) & XHCI_OP_USBCMD_HCRESET) == 0) {
            fault = 0;
            break;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = 10 * NSEC_PER_MSEC }, NULL);
    }
    if (fault) {
        return OS_ETIMEOUT;
    }

    fault = 1;
    for (unsigned int attempt = 0; attempt < 250; attempt++) {
        if ((READ_VOLATILE(controller->OpRegisters->UsbStatus) & XHCI_OP_USBSTS_NOT_READY) == 0) {
            fault = 0;
            break;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = 10 * NSEC_PER_MSEC }, NULL);
    }
    return fault ? OS_ETIMEOUT : OS_EOK;
}

static oserr_t
__XhciDisableLegacySupport(
    _In_ XhciController_t* controller)
{
    uintptr_t         registerBase = (uintptr_t)controller->CapRegisters;
    unsigned int      offset = XHCI_HCCPARAMS1_XECP(controller->HccParams1);
    volatile reg32_t* capability;
    reg32_t           value;
    unsigned int      next;
    int               fault;

    while (offset != 0) {
        // Capability offsets must stay within the xHCI register range. Registers
        // used to integrate the controller with the platform may follow it.
        if ((uint64_t)offset * 4 + sizeof(reg32_t) > controller->RegisterLength) {
            return OS_ENOTSUPPORTED;
        }
        
        capability = (volatile reg32_t*)(registerBase + ((size_t)offset * 4));
        value = READ_VOLATILE(*capability);
        next = XHCI_EXTCAP_NEXT(value);

        if (XHCI_EXTCAP_ID(value) == XHCI_EXTCAP_LEGACY_SUPPORT) {
            if ((uint64_t)offset * 4 + 2 * sizeof(reg32_t) > controller->RegisterLength) {
                return OS_ENOTSUPPORTED;
            }

            // Set OS Owned and wait for firmware to clear BIOS Owned. Clear the
            // following control/status register to disable legacy SMIs.
            WRITE_VOLATILE(*capability, value | XHCI_LEGSUP_OS_OWNED);
            fault = 1;
            for (unsigned int attempt = 0; attempt < 250; attempt++) {
                if ((READ_VOLATILE(*capability) & XHCI_LEGSUP_BIOS_OWNED) == 0) {
                    fault = 0;
                    break;
                }
                thrd_sleep(&(struct timespec) { .tv_nsec = 10 * NSEC_PER_MSEC }, NULL);
            }
            if (fault) {
                WARNING("XHCI: firmware did not release ownership before reset.");
            }
            WRITE_VOLATILE(*(volatile reg32_t*)((uintptr_t)capability + sizeof(reg32_t)), 0);
            return OS_EOK;
        }

        offset = next ? offset + next : 0;
    }
    return OS_EOK;
}

oserr_t
XhciRun(
        _In_ XhciController_t* controller)
{
    reg32_t command;
    reg32_t moderation;
    int     fault;

    TRACE("XhciRun()");

    dma_wmb();
    WRITE_VOLATILE(controller->OpRegisters->Configure, XHCI_OP_CONFIG_MAXSLOTS(controller->SlotCount));
    WRITE_VOLATILE_LOW_HIGH(controller->OpRegisters->DeviceContextBaseAddressArray,
            controller->DCBaaDeviceAddress);
    WRITE_VOLATILE_LOW_HIGH(controller->OpRegisters->CommandRingControl,
            controller->CommandRing.DeviceBase | XHCI_OP_CRCR_RING_CYCLE);

    WRITE_VOLATILE(controller->InterrupterRegisters->EventRingSegmentTableSize, XHCI_ERST_ENTRIES);
    WRITE_VOLATILE_LOW_HIGH(controller->InterrupterRegisters->EventRingDequeuePointer,
            controller->EventRingDeviceAddress | XHCI_INTERRUPTER_ERDP_BUSY);
    WRITE_VOLATILE_LOW_HIGH(controller->InterrupterRegisters->EventRingSegmentTableBaseAddress,
            controller->ErstDeviceAddress);

    // Without this write the interrupt rate is whatever the controller
    // starts with. The value it had is logged, as it differs between
    // controllers and tells how late completions came before.
    moderation = READ_VOLATILE(controller->InterrupterRegisters->Moderation);
    WRITE_VOLATILE(controller->InterrupterRegisters->Moderation,
            XHCI_INTERRUPTER_MODERATION_INTERVAL(XHCI_MODERATION_INTERVAL_250NS));
    DEBUG("XHCI %u: interrupt moderation set to %u units of 250 ns, it was %u",
          controller->Base.Device->Id, XHCI_MODERATION_INTERVAL_250NS,
          XHCI_INTERRUPTER_MODERATION_INTERVAL(moderation));
    WRITE_VOLATILE(controller->InterrupterRegisters->Management, XHCI_INTERRUPTER_MANAGEMENT_ENABLE);

    command = READ_VOLATILE(controller->OpRegisters->UsbCommand);
    command |= XHCI_OP_USBCMD_RUN | XHCI_OP_USBCMD_INTERRUPTER;
    WRITE_VOLATILE(controller->OpRegisters->UsbCommand, command);

    fault = 1;
    for (unsigned int attempt = 0; attempt < 250; attempt++) {
        if ((READ_VOLATILE(controller->OpRegisters->UsbStatus) & XHCI_OP_USBSTS_HALTED) == 0) {
            fault = 0;
            break;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = 10 * NSEC_PER_MSEC }, NULL);
    }
    return fault ? OS_ETIMEOUT : OS_EOK;
}

static oserr_t
__SetupController(
        _In_ XhciController_t* controller)
{
    unsigned int version;
    oserr_t      oserr;

    controller->HcsParams1 = READ_VOLATILE(controller->CapRegisters->HcsParams1);
    controller->HcsParams2 = READ_VOLATILE(controller->CapRegisters->HcsParams2);
    controller->HccParams1 = READ_VOLATILE(controller->CapRegisters->HccParams1);
    controller->SlotCount = XHCI_HCSPARAMS1_MAXSLOTS(controller->HcsParams1);
    controller->Base.PortCount = XHCI_HCSPARAMS1_MAXPORTS(controller->HcsParams1);
    controller->ScratchpadCount = XHCI_HCSPARAMS2_MAXSCRATCHPADS(controller->HcsParams2);
    controller->ContextSize = (controller->HccParams1 & XHCI_HCCPARAMS1_CSZ) ? 64 : 32;

    // One identity line per controller. HCIVERSION 0x0120 prints as 1.20.
    version = XHCI_HCIVERSION(READ_VOLATILE(*(volatile reg32_t*)controller->CapRegisters));
    DEBUG("XHCI %u: xHCI %x.%02x, %u slots, %u ports, %u interrupters, %zu-byte contexts",
          controller->Base.Device->Id, version >> 8, version & 0xFF,
          (unsigned int)controller->SlotCount, (unsigned int)controller->Base.PortCount,
          (unsigned int)XHCI_HCSPARAMS1_MAXINTRS(controller->HcsParams1), controller->ContextSize);

    if (controller->Base.PortCount == 0) {
        ERROR("XHCI-Failure: unsupported port count %u", (unsigned int)controller->Base.PortCount);
        return OS_EUNKNOWN;
    }
    if (controller->Base.PortCount > USB_MAX_PORTS) {
        WARNING("XHCI: limiting exposed root ports from %u to %u",
                (unsigned int)controller->Base.PortCount, (unsigned int)USB_MAX_PORTS);
        controller->Base.PortCount = USB_MAX_PORTS;
    }

    oserr = __XhciDisableLegacySupport(controller);
    if (oserr != OS_EOK) {
        ERROR("XHCI: taking the controller from the firmware failed: %u", oserr);
        return oserr;
    }

    oserr = XhciReset(controller);
    if (oserr != OS_EOK) {
        ERROR("XHCI: resetting the controller failed: %u", oserr);
        return oserr;
    }

    // Device addresses must fit the controller's address width, even when the
    // driver uses 32-bit pointers. The DMA context enforces this limit.
    oserr = DMAOpen(controller->Base.Device->Id,
        (controller->HccParams1 & XHCI_HCCPARAMS1_AC64) ? UINT64_MAX : UINT32_MAX,
        &controller->Base.DmaContext);
    if (oserr != OS_EOK) {
        ERROR("XHCI: opening the DMA context failed: %u", oserr);
        return oserr;
    }

    oserr = XhciQueueInitialize(controller);
    if (oserr != OS_EOK) {
        ERROR("XHCI: setting up the queues failed: %u", oserr);
        return oserr;
    }

    oserr = DeviceSetStage(controller->Base.Device->Id, DeviceStart);
    if (oserr != OS_EOK) {
        ERROR("XHCI: starting the device failed: %u", oserr);
        return oserr;
    }
    
    if (controller->Base.State.Phase != USB_CONTROLLER_INITIALIZING ||
        controller->State != XHCI_CONTROLLER_RUNNING) {
        return OS_EUNKNOWN;
    }

    // Keep delivery disabled through reset and bus-master setup. Bind and enable
    // the interrupt only after DMA queues exist, immediately before starting xHCI.
    oserr = DeviceInterruptEnable(&controller->Base.Interrupt);
    if (oserr != OS_EOK) {
        ERROR("XHCI: enabling the interrupt failed: %u", oserr);
        return oserr;
    }

    if (controller->Base.State.Phase != USB_CONTROLLER_INITIALIZING ||
        controller->State != XHCI_CONTROLLER_RUNNING) {
        return OS_EUNKNOWN;
    }

    oserr = XhciRun(controller);
    if (oserr != OS_EOK) {
        ERROR("XHCI: starting the controller failed: %u", oserr);
        return oserr;
    }

    oserr = UsbManagerRegisterController(&controller->Base);
    if (oserr != OS_EOK) {
        ERROR("XHCI: registering the controller with usbd failed: %u", oserr);
        return oserr;
    }

    // xHCI root port registers describe each port. Power ports that support
    // software power control, then report connected ports to usbd. The hub code
    // can query and reset them through the common HCI callbacks.
    for (size_t i = 0; i < controller->Base.PortCount; i++) {
        reg32_t status = READ_VOLATILE(controller->Ports[i].StatusControl);
        WRITE_VOLATILE(controller->Ports[i].StatusControl,
                (status & XHCI_PORT_STATUS_RW_MASK) | XHCI_PORT_STATUS_POWER | XHCI_PORT_STATUS_CHANGE_BITS);
    }
    thrd_sleep(&(struct timespec) { .tv_nsec = 20 * NSEC_PER_MSEC }, NULL);
    XhciPortScan(controller, true);
    return OS_EOK;
}

UsbManagerController_t*
HCIControllerCreate(
    _In_ Device_t* device)
{
    XhciController_t*      controller;
    struct DeviceResources resources;
    const AcpiDevice_t*    acpi;
    uintptr_t              base;
    size_t                 length;
    uint32_t               capability;
    uint32_t               operational;
    uint32_t               runtime;
    uint32_t               doorbells;
    uint32_t               ports;
    unsigned int           i;
    oserr_t                status;

    controller = (XhciController_t*)UsbManagerCreateController(device,
        USBCONTROLLER_KIND_XHCI, sizeof(*controller));
    if (controller == NULL) {
        ERROR("XHCI %u: the controller could not be created", device->Id);
        return NULL;
    }

    // Setup RPCs can yield to removal requests. Defer teardown until this
    // initialization attempt has stopped using the controller and its mappings.
    controller->Base.State.OperationsInFlight++;
    controller->State = XHCI_CONTROLLER_RUNNING;
    
    list_construct(&controller->XhciEndpoints);
    list_construct(&controller->Devices);
    
    status = DeviceSetStage(device->Id, DevicePrepare);
    if (status != OS_EOK) {
        ERROR("XHCI %u: preparing the device failed: %u", device->Id, status);
        goto error;
    }
    controller->Prepared = true;

    status = DeviceGetResources(device->Id, &resources);
    if (status != OS_EOK) {
        ERROR("XHCI %u: reading the device resources failed: %u", device->Id, status);
        goto error;
    }

    for (i = 0; i < resources.Count; i++) {
        if (resources.Registers[i].Type == DeviceIoMemoryBased) {
            controller->RegisterIo = resources.Registers[i];
            break;
        }
    }
    if (i == resources.Count) {
        ERROR("XHCI %u: the device has no memory register range (%u ranges)", device->Id, resources.Count);
        goto error;
    }
    
    status = DeviceIoAcquire(&controller->RegisterIo);
    if (status != OS_EOK) {
        ERROR("XHCI %u: mapping the registers failed: %u", device->Id, status);
        goto error;
    }
    
    controller->Base.IoBase = &controller->RegisterIo;
    base = controller->RegisterIo.Access.Memory.VirtualBase;
    length = controller->RegisterIo.Access.Memory.Length;

    // A Device Tree "snps,dwc3" node gets the RP1 profile, which also limits
    // the xHCI window to the part below the DWC3 global registers. An ACPI
    // device never takes that path (Dwc3IsDevice only accepts Device Tree
    // descriptions). Its whole first memory range is the xHCI window, as
    // Linux's xhci-plat uses it, and only xHCI registers are written.
    acpi = __AcpiDescription(device);
    if (Dwc3IsDevice(device)) {
        status = Dwc3Prepare(
            &controller->Dwc3,
            &resources,
            &controller->RegisterIo,
            &length
        );
        if (status != OS_EOK) {
            ERROR("XHCI %u: setting up the DWC3 integration failed: %u", device->Id, status);
            goto error;
        }
    } else if (acpi != NULL) {
        __AcpiAnnounce(controller, acpi);
    }

    controller->RegisterLength = length;
    if (length < sizeof(XhciCapabilityRegisters_t)) {
        ERROR("XHCI %u: the register range of %zu bytes is too short for the capability registers",
              device->Id, length);
        goto error;
    }
    
    controller->CapRegisters = (XhciCapabilityRegisters_t*)base;

    // CAPLENGTH and HCIVERSION share the first register. Read it as one
    // 32-bit register, as Linux does, since some platforms only accept 32-bit
    // reads of the block.
    capability = READ_VOLATILE(*(volatile reg32_t*)base);
    operational = XHCI_CAPLENGTH(capability);
    runtime = READ_VOLATILE(controller->CapRegisters->RuntimeOffset) & ~0x1fU;
    doorbells = READ_VOLATILE(controller->CapRegisters->DoorbellOffset) & ~3U;
    ports = XHCI_HCSPARAMS1_MAXPORTS(READ_VOLATILE(controller->CapRegisters->HcsParams1));
    
    if (operational < sizeof(XhciCapabilityRegisters_t) ||
        (uint64_t)operational + 0x400 + ports * sizeof(XhciPortRegisters_t) > length) {
        ERROR("XHCI %u: operational registers at 0x%x with %u ports do not fit %zu bytes",
              device->Id, operational, ports, length);
        goto error;
    }
    
    if ((uint64_t)runtime + 0x20 + sizeof(XhciInterrupterRegisters_t) > length ||
        (uint64_t)doorbells + 256 * sizeof(reg32_t) > length) {
        ERROR("XHCI %u: runtime registers at 0x%x or doorbells at 0x%x do not fit %zu bytes",
              device->Id, runtime, doorbells, length);
        goto error;
    }
    
    controller->OpRegisters = (XhciOperationalRegisters_t*)(base + operational);
    controller->RuntimeRegisters = (XhciRuntimeRegisters_t*)(base + runtime);
    controller->InterrupterRegisters = (XhciInterrupterRegisters_t*)(base + runtime + 0x20);
    controller->Doorbells = (volatile reg32_t*)(base + doorbells);
    controller->Ports = (XhciPortRegisters_t*)(base + operational + 0x400);

    // Disable controller interrupts before the kernel installs the common fast handler.
    WRITE_VOLATILE(controller->OpRegisters->UsbCommand,
        READ_VOLATILE(controller->OpRegisters->UsbCommand) & ~XHCI_OP_USBCMD_INTERRUPTER);
    
    status = UsbManagerConfigureInterrupt(
        &controller->Base,
        (InterruptHandler_t)OnFastInterrupt,
        sizeof(XhciController_t)
    );
    if (status != OS_EOK) {
        ERROR("XHCI %u: setting up the interrupt failed: %u", device->Id, status);
        goto error;
    }

    status = __SetupController(controller);
    if (status != OS_EOK) {
        ERROR("XHCI %u: setting up the controller failed: %u", device->Id, status);
        goto error;
    }
    
    if (!UsbManagerCompleteControllerInitialization(&controller->Base)) {
        ERROR("XHCI %u: a fatal interrupt or a removal asked for teardown during setup", device->Id);
        goto error;
    }
    
    controller->Base.State.OperationsInFlight--;
    return &controller->Base;

error:
    controller->Base.State.OperationsInFlight--;
    HCIControllerDestroy(&controller->Base);
    return NULL;
}

oserr_t
HCIControllerDestroy(
    _In_ UsbManagerController_t* baseController)
{
    XhciController_t* controller = (XhciController_t*)baseController;
    oserr_t           status;

    // Register teardown for retries before any step can fail, including cleanup
    // after failed initialization. The manager removes the controller only after
    // all resources are released. Device IPC may yield while another unregister
    // request or monitor tick tries to destroy the same controller.
    if (!UsbManagerBeginControllerDestroy(baseController)) {
        return OS_EBUSY;
    }

    if (controller->State == XHCI_CONTROLLER_RUNNING) {
        controller->State = XHCI_CONTROLLER_STOPPING;
    }
    
    if (controller->State != XHCI_CONTROLLER_HALTED) {
        if (controller->OpRegisters != NULL) {
            status = XhciHalt(controller);
            if (status != OS_EOK) {
                ERROR("XHCI teardown: halt failed (%u); keeping hardware resources", status);
                goto retry;
            }
        }
        controller->State = XHCI_CONTROLLER_HALTED;
    }

    // The controller must be halted before removing interrupts and DMA mappings.
    // Keep the device prepared until both are removed, since native platforms
    // still need their power and address translation resources. After DeviceStop
    // succeeds, retries must not access MMIO.
    status = DeviceInterruptDestroy(&baseController->Interrupt);
    if (status != OS_EOK) {
        WARNING("XHCI teardown: interrupt release failed (%u); retry pending", status);
        goto retry;
    }

    status = XhciQueueDestroy(controller);
    if (status != OS_EOK) {
        WARNING("XHCI teardown: queue release failed (%u); retry pending", status);
        goto retry;
    }
    
    status = DMAClose(&baseController->DmaContext);
    if (status != OS_EOK) {
        goto retry;
    }
    
    // Restore the wrapper before stopping the device, while MMIO is accessible.
    // Keep state from partial preparation or failed restoration until this succeeds.
    status = Dwc3Release(&controller->Dwc3);
    if (status != OS_EOK) {
        WARNING("XHCI teardown: DWC3 release failed (%u); retry pending", status);
        goto retry;
    }
    
    if (controller->Prepared) {
        status = DeviceSetStage(baseController->Device->Id, DeviceStop);
        if (status != OS_EOK) {
            WARNING("XHCI teardown: activation release failed (%u); retry pending", status);
            goto retry;
        }
        controller->Prepared = false;
    }
    
    if (baseController->IoBase != NULL) {
        status = DeviceIoRelease(baseController->IoBase);
        if (status != OS_EOK) {
            WARNING("XHCI teardown: register detach failed (%u); retry pending", status);
            goto retry;
        }
        baseController->IoBase = NULL;
    }
    
    TRACE("XHCI teardown: released controller %u", baseController->Device->Id);
    UsbManagerDestroyController(baseController);
    free(controller);
    return OS_EOK;

retry:
    UsbManagerRetryControllerDestroy(baseController);
    return status;
}
