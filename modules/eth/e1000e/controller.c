/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Controller creation and destruction. E1000eControllerCreate runs the setup
 * steps in order and records how far it got in E1000eController_t.State.
 * E1000eControllerDestroy walks back from that state, and can be called again
 * after a failure.
 *
 * Logging: each failure is logged once, where it is detected, with the device
 * ID. The e1000e functions called from here log their own failures, so only
 * calls into the DDK and the common Ethernet code are logged in this file.
 */

#include <ddk/devices/resources.h>
#include <ddk/utils.h>

#include "e1000e.h"

static const struct EthernetOperations g_operations = {
    .Prepare = E1000eQueuesPrepare,
    .Start = E1000eQueuesStart,
    .Stop = E1000eQueuesStop,
    .Submit = E1000eTransferSubmit,
    .ReadLink = E1000eLinkUpdate,
    .Poll = E1000eTransferPoll,
    .BatchEnd = E1000eTransferBatchEnd
};

// What the card needs from the client's packet slots, and the checksum work it
// offers. It takes a frame at any address, and needs no receive slot before the
// start.
static const struct EthernetRegistrationConfig g_registrationConfig = {
    .MinRxSlots = 0,
    .Headroom = 0,
    .Tailroom = E1000E_RX_TAILROOM,
    .BufferAlignment = 1,
    .Features = CTT_NETADAPTER_FEATURE_TX_CHECKSUM | CTT_NETADAPTER_FEATURE_RX_CHECKSUM
};

/**
 * Find BAR0 among the device's resources. deviced only lists windows that the
 * driver may map.
 */
static oserr_t
__FindRegisterWindow(
    _In_  E1000eController_t* controller,
    _Out_ DeviceIo_t*         windowOut)
{
    struct DeviceResources resources;
    const DeviceIo_t*      bar0 = &controller->Device->IoSpaces[0];
    uuid_t                 deviceId = controller->Device->Base.Id;
    oserr_t                status;

    status = DeviceGetResources(deviceId, &resources);
    if (status != OS_EOK) {
        ERROR("e1000e %u: reading the device resources failed: %u", deviceId, status);
        return status;
    }

    for (uint32_t i = 0; i < resources.Count && i < DEVICE_MAX_REGISTERS; i++) {
        if (resources.Registers[i].Id == bar0->Id) {
            *windowOut = resources.Registers[i];
            return OS_EOK;
        }
    }
    ERROR("e1000e %u: BAR0 is not among the %u device resources", deviceId, resources.Count);
    return OS_ENOENT;
}

/**
 * Prepare the PCI device and map BAR0. Moves the controller from
 * E1000E_STATE_NEW to E1000E_STATE_PREPARED and then E1000E_STATE_MAPPED as
 * each step succeeds.
 */
static oserr_t
__MapDevice(
    _InOut_ E1000eController_t* controller)
{
    uuid_t  deviceId = controller->Device->Base.Id;
    oserr_t status;

    // This lets the card answer reads and writes of BAR0. No register may be
    // touched before.
    status = DeviceSetStage(deviceId, DevicePrepare);
    if (status != OS_EOK) {
        ERROR("e1000e %u: preparing the PCI device failed: %u", deviceId, status);
        return status;
    }
    controller->State = E1000E_STATE_PREPARED;

    status = __FindRegisterWindow(controller, &controller->Registers);
    if (status != OS_EOK) {
        return status;
    }
    if (controller->Registers.Type != DeviceIoMemoryBased ||
        controller->Registers.Access.Memory.Length < E1000E_REGISTER_WINDOW_SIZE) {
        ERROR("e1000e %u: BAR0 is not a memory window of at least 0x%x bytes (type %u)",
            deviceId, E1000E_REGISTER_WINDOW_SIZE, controller->Registers.Type);
        return OS_ENOTSUPPORTED;
    }

    status = DeviceIoAcquire(&controller->Registers);
    if (status != OS_EOK) {
        ERROR("e1000e %u: mapping BAR0 failed: %u", deviceId, status);
        return status;
    }
    controller->State = E1000E_STATE_MAPPED;
    return OS_EOK;
}

/**
 * Bring the card into a known state: check that it answers, turn off the PCIe
 * power saving, make its PHY reachable, reset it, read its MAC address and set up
 * the MAC.
 * Requires E1000E_STATE_MAPPED.
 */
static oserr_t
__ResetMac(
    _InOut_ E1000eController_t* controller)
{
    oserr_t status;

    status = E1000eMacIdentify(controller);
    if (status != OS_EOK) {
        return status;
    }
    controller->Family->DisableLinkPowerSaving(controller);

    // The reset includes the PHY on some chips, so the PHY must answer before it.
    status = controller->Family->PreparePhy(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The firmware can boot from the network, so the card may still be
    // running. The reset stops it, and makes it load its own MAC address.
    status = E1000eMacReset(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000eMacReadAddress(controller);
    if (status != OS_EOK) {
        return status;
    }
    return E1000eMacSetup(controller);
}

/**
 * Set up the interrupt. Polling moves frames as well, so a missing interrupt is
 * not fatal. What was set up is released again first, as a leftover handler
 * could still run.
 * @return OS_EOK with or without an interrupt. Otherwise the error of the
 *         release, and the creation must fail.
 */
static oserr_t
__SetupInterrupt(
    _InOut_ E1000eController_t* controller,
    _In_    uint32_t            modes)
{
    uuid_t  deviceId = controller->Device->Base.Id;
    oserr_t status;

    if (modes == 0) {
        NOTICE("e1000e %u: interrupts are left out of this build, polling every %u ms",
            deviceId, E1000E_POLL_INTERVAL_MS);
        return OS_EOK;
    }

    // E1000eInterruptRegister logs the step that failed.
    status = E1000eInterruptRegister(controller, modes);
    if (status == OS_EOK) {
        return OS_EOK;
    }
    WARNING("e1000e %u: there is no interrupt (%u), polling every %u ms",
        deviceId, status, E1000E_POLL_INTERVAL_MS);
    return E1000eInterruptUnregister(controller);
}

/**
 * Open the DMA context, set up the interrupt, let the card do DMA and publish
 * the network adapter. The card is reset at this point, so it starts no DMA and
 * raises no interrupt before a client starts the adapter.
 */
static oserr_t
__PublishAdapter(
    _InOut_ E1000eController_t* controller)
{
    uuid_t  deviceId = controller->Device->Base.Id;
    oserr_t status;

    // Descriptors hold 64-bit addresses, so the card can reach all memory.
    status = DMAOpen(deviceId, UINT64_MAX, &controller->Dma);
    if (status != OS_EOK) {
        ERROR("e1000e %u: opening the DMA context failed: %u", deviceId, status);
        return status;
    }

    status = __SetupInterrupt(controller, E1000E_INTERRUPT_MODES);
    if (status != OS_EOK) {
        return status;
    }

    // This turns on bus mastering.
    status = DeviceSetStage(deviceId, DeviceStart);
    if (status != OS_EOK) {
        ERROR("e1000e %u: starting the PCI device failed: %u", deviceId, status);
        return status;
    }

    // The common code maps every client slot for the card through this
    // context. Teardown releases the pools before the context is closed.
    controller->Adapter.Dma = controller->Dma;
    status = EthernetRegister(
        &controller->Adapter,
        deviceId,
        controller->Mac,
        &g_registrationConfig
    );
    if (status != OS_EOK) {
        ERROR("e1000e %u: publishing the network adapter failed: %u", deviceId, status);
    }
    return status;
}

oserr_t
E1000eControllerCreate(
    _InOut_ E1000eController_t* controller,
    _In_    BusDevice_t*        device)
{
    oserr_t status;

    if (controller->State != E1000E_STATE_NEW) {
        ERROR("e1000e %u: the controller has already been set up", device->Base.Id);
        return OS_EBUSY;
    }

    controller->Device = device;
    controller->Adapter.Controller = controller;
    controller->Adapter.Operations = &g_operations;
    controller->Family = E1000eFamilyFind(device->Base.VendorId, device->Base.ProductId);
    if (controller->Family == NULL) {
        ERROR("e1000e %u: device 0x%04x:0x%04x is not supported",
            device->Base.Id, device->Base.VendorId, device->Base.ProductId);
        return OS_ENOTSUPPORTED;
    }

    // The order below is fixed by the hardware. Registers need a prepared PCI
    // device. The PHY is reached through the MAC, and a MAC reset undoes the
    // MAC settings, so the MAC is reset first. The adapter is published last,
    // once everything it can call is in place.
    status = __MapDevice(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __ResetMac(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = controller->Family->StartPhy(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __PublishAdapter(controller);
    if (status != OS_EOK) {
        return status;
    }
    controller->State = E1000E_STATE_READY;
    return OS_EOK;
}

static oserr_t
__StopDevice(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    status = DeviceSetStage(controller->Device->Base.Id, DeviceStop);
    if (status != OS_EOK) {
        ERROR("e1000e %u: stopping the PCI device failed: %u", controller->Device->Base.Id, status);
    }
    return status;
}

/**
 * Teardown stage for E1000E_STATE_STOPPING: reset the card for the last time
 * and cancel every slot it may still hold. Moves the controller to
 * E1000E_STATE_STOPPED, or to E1000E_STATE_ABANDONED when the card is gone.
 */
static oserr_t
__StopCard(
    _InOut_ E1000eController_t* controller)
{
    oserr_t status;

    // The card's firmware may use the card again from here on. A card that
    // never answered was not set up, and is not written.
    if (controller->Hardware != E1000E_HARDWARE_UNKNOWN) {
        status = controller->Family->ReleaseControl(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    // The PHY is left as it is: it is never isolated or powered down. The reset
    // logs the step that failed.
    status = EthernetQueuesReset(&controller->Adapter);
    if (status == OS_EOK) {
        controller->State = E1000E_STATE_STOPPED;
        return OS_EOK;
    }
    if (controller->Hardware != E1000E_HARDWARE_LOST) {
        return status;
    }

    // A card that is gone never confirms the reset, so trying again would not
    // end. The NVMe driver has the same rule for a controller that does not
    // stop (Decision 5 in docs/nvme-driver-design.md): bus mastering off stops
    // a card that still listens, and one that does not finds its memory still
    // allocated. So a failed stop of the device changes nothing here, and
    // __StopDevice has logged it.
    (void)__StopDevice(controller);
    controller->State = E1000E_STATE_ABANDONED;
    ERROR("e1000e %u: the card is gone, so its rings and packet slots are kept for good",
        controller->Device->Base.Id);
    return OS_EDEVFAULT;
}

/**
 * Teardown stage for E1000E_STATE_STOPPED: release everything except the
 * register mapping. Each call below does nothing when its work is already
 * done, so a retry may repeat the calls that succeeded on an earlier attempt.
 */
static oserr_t
__ReleaseResources(
    _InOut_ E1000eController_t* controller)
{
    uuid_t  deviceId = controller->Device->Base.Id;
    oserr_t status;

    // The handler reads the registers and wakes the module, so it goes before
    // anything else. E1000eInterruptUnregister logs its own failure.
    status = E1000eInterruptUnregister(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The client pools are unmapped through the DMA context, so they go before
    // it.
    status = EthernetCleanup(&controller->Adapter);
    if (status != OS_EOK) {
        ERROR("e1000e %u: releasing the adapter state failed: %u", deviceId, status);
        return status;
    }

    status = DMAFree(&controller->Queues.Storage.Buffer);
    if (status != OS_EOK) {
        ERROR("e1000e %u: freeing the rings failed: %u", deviceId, status);
        return status;
    }

    status = DMAClose(&controller->Dma);
    if (status != OS_EOK) {
        ERROR("e1000e %u: closing the DMA context failed: %u", deviceId, status);
        return status;
    }
    return __StopDevice(controller);
}

oserr_t
E1000eControllerDestroy(
    _InOut_ E1000eController_t* controller)
{
    oserr_t status;

    if (controller->State == E1000E_STATE_ABANDONED) {
        return OS_EDEVFAULT;
    }

    // Before mapping, nothing was written to the card.
    if (controller->State == E1000E_STATE_NEW) {
        controller->State = E1000E_STATE_DESTROYED;
        return OS_EOK;
    }
    if (controller->State == E1000E_STATE_PREPARED) {
        status = __StopDevice(controller);
        if (status != OS_EOK) {
            return status;
        }
        controller->State = E1000E_STATE_DESTROYED;
        return OS_EOK;
    }

    // The stages below fall through into each other. A stage that fails
    // returns with its state kept, and the next call starts from it again.
    if (controller->State == E1000E_STATE_READY) {
        EthernetUnregister(&controller->Adapter);
        controller->State = E1000E_STATE_STOPPING;
    } else if (controller->State == E1000E_STATE_MAPPED) {
        controller->State = E1000E_STATE_STOPPING;
    }

    if (controller->State == E1000E_STATE_STOPPING) {
        status = __StopCard(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (controller->State == E1000E_STATE_STOPPED) {
        status = __ReleaseResources(controller);
        if (status != OS_EOK) {
            return status;
        }
        controller->State = E1000E_STATE_UNMAPPING;
    }

    if (controller->State == E1000E_STATE_UNMAPPING) {
        status = DeviceIoRelease(&controller->Registers);
        if (status != OS_EOK) {
            ERROR("e1000e %u: unmapping BAR0 failed: %u", controller->Device->Base.Id, status);
            return status;
        }
        controller->State = E1000E_STATE_DESTROYED;
    }
    return OS_EOK;
}
