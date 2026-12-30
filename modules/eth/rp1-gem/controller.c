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
 * Controller creation and destruction. Rp1GemControllerCreate runs the setup
 * steps in order and records how far it got in Rp1GemController_t.State.
 * Rp1GemControllerDestroy walks back from that state, and can be called again
 * after a failure.
 *
 * Logging: each failure is logged once, where it is detected, with the device
 * ID where one is known. The GEM functions called from here log their own
 * failures, so only calls into the DDK and the common Ethernet code are logged
 * in this file.
 */

#include <ddk/devices/clock.h>
#include <ddk/devices/firmware_node.h>
#include <ddk/devices/platform.h>
#include <ddk/dma/dma.h>
#include <os/syslog.h>
#include <string.h>

#include "rp1-gem.h"

// RP1 gives the GEM one register window.
#define RP1_GEM_REGISTER_WINDOW_COUNT 1U

// The PHY sits directly below the GEM, which is its MDIO bus
// (ethernet@100000 and ethernet-phy@1 on the Pi 5). No MDIO node sits
// between them.
static const EthernetFirmwareRules_t g_firmwareRules = {
    .Depth = 1,
    .MdioCompatible = NULL
};

// Receive slots the client must have posted before the common code starts
// the queues. A frame that arrives while no slot is posted is dropped.
#define RP1_GEM_MIN_RX_SLOTS 4U

static const struct EthernetOperations g_operations = {
    .Prepare = Rp1GemQueuesPrepare,
    .Start = Rp1GemQueuesStart,
    .Stop = Rp1GemQueuesStop,
    .Submit = Rp1GemTransferSubmit,
    .ReadLink = Rp1GemLinkRead,
    .Poll = Rp1GemTransferPoll
};

// The GEM reads and writes client slots directly. It writes a received frame
// RP1_GEM_RX_OFFSET bytes into its buffer, so each slot needs that much room
// in front of the frame, and RP1_GEM_RX_TAILROOM after a full frame for the
// rest of the buffer. Frames start 2 bytes past an even address, which keeps
// the IP header on a 4-byte boundary. The buffer in front of a receive frame
// must also start on a 64-byte boundary (see the netadapter_pool contract),
// and other receive slots are refused at submit. Checksum offload is off.
static const struct EthernetRegistrationConfig g_registrationConfig = {
    .MinRxSlots = RP1_GEM_MIN_RX_SLOTS,
    .Headroom = RP1_GEM_RX_OFFSET,
    .Tailroom = RP1_GEM_RX_TAILROOM,
    .BufferAlignment = RP1_GEM_RX_OFFSET,
    .Features = 0
};

bool
Rp1GemMatchesDevice(
    _In_ const Device_t* device)
{
    const PlatformDevice_t* platform = (const PlatformDevice_t*)device;
    size_t                  offset = 0;

    if (device->Length != sizeof(PlatformDevice_t) || !PlatformDeviceValidate(platform)) {
        return false;
    }

    // Compatibles is a list of strings, each ending in a zero byte.
    while (offset < platform->CompatibleLength) {
        if (!strcmp(platform->Compatibles + offset, RP1_GEM_COMPATIBLE)) {
            return true;
        }
        offset += strlen(platform->Compatibles + offset) + 1;
    }
    return false;
}

/**
 * Check that an address can be used as the MAC's own address. The lowest bit
 * of the first byte marks a group (multicast) address, and the all-zero
 * address is what an unpatched device tree holds.
 */
static bool
__ValidMac(
    _In_ const uint8_t* mac)
{
    return !(mac[0] & 1) && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
}

static oserr_t
__ReadMac(
    _InOut_ Rp1GemController_t* controller)
{
    uint32_t bottom;
    uint32_t top;

    if (controller->Configuration.MacPresent) {
        memcpy(controller->Mac, controller->Configuration.Mac, RP1_GEM_MAC_ADDRESS_SIZE);
    } else {
        // The device tree may have no address. In that case the bootloader may
        // have left a usable one in the GEM. Read it before the setup writes
        // ours, and never make up an address that several boards would share.
        bottom = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_SA1B);
        top = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_SA1T);

        controller->Mac[0] = bottom;
        controller->Mac[1] = bottom >> 8;
        controller->Mac[2] = bottom >> 16;
        controller->Mac[3] = bottom >> 24;
        controller->Mac[4] = top;
        controller->Mac[5] = top >> 8;
    }

    if (!__ValidMac(controller->Mac)) {
        ERROR("RP1 GEM %u: no usable MAC address from %s: %02x:%02x:%02x:%02x:%02x:%02x",
            controller->Device->Id,
            controller->Configuration.MacPresent ? "firmware" : "the GEM",
            controller->Mac[0], controller->Mac[1], controller->Mac[2],
            controller->Mac[3], controller->Mac[4], controller->Mac[5]);
        return OS_ENOENT;
    }
    return OS_EOK;
}

/**
 * Read what firmware says about the wiring, the AXI settings and which
 * clock is pclk. This touches no hardware, so it runs before the platform
 * device is prepared.
 */
static oserr_t
__ReadFirmware(
    _InOut_ Rp1GemController_t* controller)
{
    DeviceFirmwareNode_t node;
    uuid_t               deviceId = controller->Device->Id;
    uint32_t             count;
    oserr_t              status;

    ETHERNET_LOG("RP1 GEM init: firmware configuration device=%u", deviceId);
    status = EthernetFirmwareRead(deviceId, &g_firmwareRules, &controller->Configuration);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: reading the firmware Ethernet configuration failed: %u", deviceId, status);
        return status;
    }

    ETHERNET_LOG("RP1 GEM firmware: mode=%u PHY-address=%u PHY-node=%u MDIO-node=%u max-speed=%u",
        controller->Configuration.Mode, controller->Configuration.PhyAddress,
        controller->Configuration.PhyNode, controller->Configuration.MdioNode,
        controller->Configuration.MaxSpeed);

    // The PHY adds both RGMII clock delays on every board that uses RP1, and
    // the MAC setup relies on that. Any other mode needs MAC delay settings
    // this driver does not have.
    if (controller->Configuration.Mode != EthernetPhyModeRgmiiId) {
        ERROR("RP1 GEM %u: PHY mode %u is not supported, only rgmii-id (%u) is",
            deviceId, controller->Configuration.Mode, EthernetPhyModeRgmiiId);
        return OS_ENOTSUPPORTED;
    }

    // The PHY must sit directly on the GEM's own management port.
    if (controller->Configuration.MdioOffset != 0 || controller->Configuration.MdioLength != 0) {
        ERROR("RP1 GEM %u: firmware describes a separate MDIO block (offset 0x%x, length %u), "
            "the GEM's own MDIO port is required",
            deviceId, controller->Configuration.MdioOffset, controller->Configuration.MdioLength);
        return OS_ENOTSUPPORTED;
    }

    status = DeviceFirmwareNodeRead(deviceId, &node);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: reading the firmware node failed: %u", deviceId, status);
        return status;
    }

    status = Rp1GemAxiDecode(&node, &controller->Axi);
    if (status != OS_EOK) {
        DeviceFirmwareNodeDestroy(&node);
        ERROR("RP1 GEM %u: decoding the AXI settings failed: %u", deviceId, status);
        return status;
    }

    // The clocks are found by name, as the binding names them, so the order
    // of "clocks" in the tree does not matter.
    status = DeviceFirmwareNodeStringIndex(&node, "clock-names", RP1_GEM_PCLK_NAME, &controller->PclkIndex, &count);
    DeviceFirmwareNodeDestroy(&node);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: clock-names has no usable \"%s\" entry: %u", deviceId, RP1_GEM_PCLK_NAME, status);
        return status;
    }

    ETHERNET_LOG("RP1 GEM firmware: AXI fields=0x%x read-pipe=%u write-pipe=%u",
        controller->Axi.Fields, controller->Axi.ReadPipe, controller->Axi.WritePipe);
    return OS_EOK;
}

/**
 * Prepare the platform device, pick the MDC divider and map the register
 * window. Moves the controller from RP1_GEM_STATE_NEW to
 * RP1_GEM_STATE_PREPARED and then RP1_GEM_STATE_MAPPED as each step succeeds.
 */
static oserr_t
__MapDevice(
    _InOut_ Rp1GemController_t* controller)
{
    struct DeviceResources resources;
    uuid_t                 deviceId = controller->Device->Id;
    uint64_t               pclkHz;
    oserr_t                status;

    // deviced starts the Ethernet clocks. No register may be touched before this.
    ETHERNET_LOG("RP1 GEM init: platform prepare");
    status = DeviceSetStage(deviceId, DevicePrepare);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: preparing the platform device failed: %u", deviceId, status);
        return status;
    }
    controller->State = RP1_GEM_STATE_PREPARED;

    status = DeviceClockGetRate(deviceId, controller->PclkIndex, &pclkHz);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: reading the pclk rate failed: %u", deviceId, status);
        return status;
    }

    status = Rp1GemMdioClockDivider(pclkHz, &controller->MdcDivider);
    if (status != OS_EOK) {
        return status;
    }
    ETHERNET_LOG("RP1 GEM clocks: pclk=%llu Hz MDC-divider=%u", (unsigned long long)pclkHz, controller->MdcDivider);

    ETHERNET_LOG("RP1 GEM init: resources");
    status = DeviceGetResources(deviceId, &resources);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: reading the device resources failed: %u", deviceId, status);
        return status;
    }
    if (resources.Count != RP1_GEM_REGISTER_WINDOW_COUNT) {
        ERROR("RP1 GEM %u: the device has %u register windows, expected %u",
            deviceId, resources.Count, RP1_GEM_REGISTER_WINDOW_COUNT);
        return OS_ENOTSUPPORTED;
    }
    controller->Registers = resources.Registers[0];

    ETHERNET_LOG("RP1 GEM init: map registers");
    status = DeviceIoAcquire(&controller->Registers);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: mapping the register window failed: %u", deviceId, status);
        return status;
    }
    controller->State = RP1_GEM_STATE_MAPPED;
    return OS_EOK;
}

/**
 * Identify the GEM, take the MAC address, stop whatever an earlier owner left
 * running and set the GEM up. Requires RP1_GEM_STATE_MAPPED.
 */
static oserr_t
__ResetMac(
    _InOut_ Rp1GemController_t* controller)
{
    oserr_t status;

    ETHERNET_LOG("RP1 GEM init: identify");
    status = Rp1GemMacIdentify(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The address has to be read before the setup below writes ours.
    status = __ReadMac(controller);
    if (status != OS_EOK) {
        return status;
    }
    ETHERNET_LOG("RP1 GEM MAC: %02x:%02x:%02x:%02x:%02x:%02x source=%s",
        controller->Mac[0], controller->Mac[1], controller->Mac[2], controller->Mac[3],
        controller->Mac[4], controller->Mac[5],
        controller->Configuration.MacPresent ? "firmware" : "GEM");

    // The bootloader can boot from the network, so the transmitter and
    // receiver may still be running. They must be off before the setup.
    ETHERNET_LOG("RP1 GEM init: stop");
    status = Rp1GemMacStop(controller);
    if (status != OS_EOK) {
        return status;
    }

    ETHERNET_LOG("RP1 GEM init: MAC setup");
    return Rp1GemMacInitialize(controller);
}

/**
 * Pulse the PHY's reset line, when the firmware names one, then find and
 * configure the PHY over MDIO. Requires a set up GEM, since the MDIO port is
 * part of it.
 */
static oserr_t
__StartPhy(
    _InOut_ Rp1GemController_t* controller)
{
    PhyConfiguration_t configuration = {
        .Mode = controller->Configuration.Mode,
        .Address = controller->Configuration.PhyAddress,
        .MaxSpeed = controller->Configuration.MaxSpeed,
        .ResetMode = PhyResetModeSoftware
    };
    uuid_t             deviceId = controller->Device->Id;
    oserr_t            status;

    // The device is prepared, which the line request needs. The pulse logs
    // its own failure, with the device and the line.
    ETHERNET_LOG("RP1 GEM init: PHY reset");
    status = EthernetFirmwareResetPhy(&controller->Configuration);
    if (status != OS_EOK) {
        return status;
    }

    controller->Mdio.Registers = &controller->Registers;
    status = MdioInitialize(
        &controller->Bus,
        &g_rp1GemMdioOperations,
        &controller->Mdio,
        controller->Configuration.PhyAddress
    );
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: PHY address %u is not a valid MDIO address: %u",
            deviceId, controller->Configuration.PhyAddress, status);
        return status;
    }

    ETHERNET_LOG("RP1 GEM init: PHY setup");
    status = PhyInitialize(
        &controller->Phy,
        &controller->Bus,
        &configuration
    );
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: setting up the PHY at address %u failed: %u",
            deviceId, controller->Configuration.PhyAddress, status);
    }
    return status;
}

/**
 * Register the interrupt. Polling can still move frames, so a missing
 * interrupt is not fatal. Whatever was set up is undone first, because a
 * half-installed handler must not be left behind.
 * @return OS_EOK with or without an interrupt, or the error from undoing a
 *         partial setup.
 */
static oserr_t
__RegisterInterrupt(
    _InOut_ Rp1GemController_t* controller)
{
    oserr_t status;

    ETHERNET_LOG("RP1 GEM init: interrupt");
    status = Rp1GemInterruptRegister(controller);
    if (status == OS_EOK) {
        return OS_EOK;
    }

    WARNING("RP1 GEM %u: interrupt unavailable (%u), polling every %u ms",
        controller->Device->Id, status, RP1_GEM_POLL_INTERVAL_MS);
    return Rp1GemInterruptUnregister(controller);
}

oserr_t
Rp1GemControllerCreate(
    _InOut_ Rp1GemController_t* controller,
    _In_    Device_t*           device)
{
    oserr_t status;

    if (controller->State != RP1_GEM_STATE_NEW) {
        ERROR("RP1 GEM %u: the controller has already been set up", device->Id);
        return OS_EBUSY;
    }

    controller->Device = device;
    controller->Adapter.Controller = controller;
    controller->Adapter.Operations = &g_operations;

    if (!Rp1GemMatchesDevice(device)) {
        ERROR("RP1 GEM %u: the device is not a %s", device->Id, RP1_GEM_COMPATIBLE);
        return OS_ENOTSUPPORTED;
    }

    // The order below is fixed by the hardware. Firmware is read first, since
    // it touches nothing. Registers need a prepared platform device. The PHY
    // is reached through the GEM's MDIO port, so the GEM is set up first.
    // deviced allows DMA only for a prepared GEM. The platform wants the
    // interrupt handler in place before the device starts, and the adapter is
    // published last, once everything it can call is in place.
    status = __ReadFirmware(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __MapDevice(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __ResetMac(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __StartPhy(controller);
    if (status != OS_EOK) {
        return status;
    }

    ETHERNET_LOG("RP1 GEM init: DMA context");
    status = DMAOpen(device->Id, RP1_GEM_DMA_ADDRESS_LIMIT, &controller->Dma);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: opening the DMA context failed: %u", device->Id, status);
        return status;
    }

    status = __RegisterInterrupt(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceSetStage(device->Id, DeviceStart);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: starting the platform device failed: %u", device->Id, status);
        return status;
    }

    // The common code maps every client slot for the GEM through this
    // context. Teardown releases the pools before the context is closed.
    controller->Adapter.Dma = controller->Dma;
    status = EthernetRegister(
        &controller->Adapter,
        device->Id,
        controller->Mac,
        &g_registrationConfig
    );
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: publishing the network adapter failed: %u", device->Id, status);
        return status;
    }

    controller->State = RP1_GEM_STATE_READY;
    ETHERNET_LOG("RP1 GEM init: ready, PHY 0x%08x at address %u, adapter published",
        controller->Phy.Id, controller->Configuration.PhyAddress);
    return OS_EOK;
}

/**
 * Teardown stage for RP1_GEM_STATE_STOPPED: release everything except the
 * register mapping. Each call below does nothing when its work is already
 * done, so a retry may repeat the calls that succeeded on an earlier attempt.
 */
static oserr_t
__ReleaseResources(
    _InOut_ Rp1GemController_t* controller)
{
    uuid_t  deviceId = controller->Device->Id;
    oserr_t status;

    // Stop interrupt delivery before releasing memory or the register window.
    // Rp1GemInterruptUnregister logs its own failure.
    status = Rp1GemInterruptUnregister(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The client pools are unmapped through the DMA context, so they go first.
    status = EthernetCleanup(&controller->Adapter);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: releasing the adapter state failed: %u", deviceId, status);
        return status;
    }

    // The queues have stopped, so an unreachable PHY must not block the release.
    if (controller->Phy.Bus != NULL) {
        status = PhyStop(&controller->Phy);
        if (status != OS_EOK) {
            WARNING("RP1 GEM %u: PHY isolation failed after the queues stopped: %u", deviceId, status);
        }
        controller->Phy.Bus = NULL;
    }

    status = DMAFree(&controller->Queues.Storage.Buffer);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: freeing the queue storage failed: %u", deviceId, status);
        return status;
    }

    status = DMAClose(&controller->Dma);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: closing the DMA context failed: %u", deviceId, status);
        return status;
    }

    // deviced refuses to stop a GEM that still holds DMA or interrupt
    // references, which is why both went first.
    status = DeviceSetStage(deviceId, DeviceStop);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: stopping the platform device failed: %u", deviceId, status);
    }
    return status;
}

oserr_t
Rp1GemControllerDestroy(
    _InOut_ Rp1GemController_t* controller)
{
    oserr_t status;

    // Before mapping, no MAC or PHY setup can exist.
    if (controller->State == RP1_GEM_STATE_NEW) {
        controller->State = RP1_GEM_STATE_DESTROYED;
        return OS_EOK;
    }
    if (controller->State == RP1_GEM_STATE_PREPARED) {
        status = DeviceSetStage(controller->Device->Id, DeviceStop);
        if (status != OS_EOK) {
            ERROR("RP1 GEM %u: stopping the platform device failed: %u", controller->Device->Id, status);
            return status;
        }
        controller->State = RP1_GEM_STATE_DESTROYED;
        return OS_EOK;
    }

    // The stages below fall through into each other. A stage that fails
    // returns with its state kept, and the next call starts from it again.
    if (controller->State == RP1_GEM_STATE_READY) {
        EthernetUnregister(&controller->Adapter);
        controller->State = RP1_GEM_STATE_STOPPING;
    } else if (controller->State == RP1_GEM_STATE_MAPPED) {
        controller->State = RP1_GEM_STATE_STOPPING;
    }

    if (controller->State == RP1_GEM_STATE_STOPPING) {
        // Stops the GEM and cancels every slot it may still hold. A window
        // that never proved to hold a usable GEM is left alone by the stop.
        status = EthernetQueuesReset(&controller->Adapter);
        if (status != OS_EOK) {
            ERROR("RP1 GEM %u: stopping the queues failed: %u", controller->Device->Id, status);
            return status;
        }
        controller->State = RP1_GEM_STATE_STOPPED;
    }

    if (controller->State == RP1_GEM_STATE_STOPPED) {
        status = __ReleaseResources(controller);
        if (status != OS_EOK) {
            return status;
        }
        controller->State = RP1_GEM_STATE_UNMAPPING;
    }

    if (controller->State == RP1_GEM_STATE_UNMAPPING) {
        status = DeviceIoRelease(&controller->Registers);
        if (status != OS_EOK) {
            ERROR("RP1 GEM %u: unmapping the register window failed: %u", controller->Device->Id, status);
            return status;
        }
        controller->State = RP1_GEM_STATE_DESTROYED;
        controller->Hardware.State = RP1_GEM_HARDWARE_UNKNOWN;
    }
    return OS_EOK;
}
