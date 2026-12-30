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
 * Virtio network device implementation
 * 
 * Device setup and teardown, and reads of the device configuration.
 */

#include <os/syslog.h>
#include <stddef.h>

#include "virtio-net.h"

static const struct EthernetOperations g_operations = {
    .Prepare = VirtioNetQueuesPrepare,
    .Start = VirtioNetQueuesStart,
    .Stop = VirtioNetQueuesStop,
    .Submit = VirtioNetQueuePacket,
    .ReadLink = VirtioNetReadLink,
    .Poll = VirtioNetPoll,
    .BatchEnd = VirtioNetBatchEnd
};

uint64_t
VirtioNetChecksumFeatures(
    _In_ uint64_t features)
{
    uint64_t result = 0;

    if (features & VIRTIO_NET_F_CSUM) {
        result |= CTT_NETADAPTER_FEATURE_TX_CHECKSUM;
    }
    if (features & VIRTIO_NET_F_GUEST_CSUM) {
        result |= CTT_NETADAPTER_FEATURE_RX_CHECKSUM;
    }
    return result;
}

/**
 * @brief Read the MAC address in one pass over the device configuration.
 *
 * @param device Device whose configuration is being read.
 * @param mac Output buffer. Must have room for 6 bytes.
 * @return OS_EOK on success, OS_EBUSY if the configuration changed during the
 *         read, otherwise a read or MAC address error.
 */
static oserr_t
__ReadMacAddressOnce(
    _In_  VirtioNetDevice_t* device,
    _Out_ uint8_t            mac[6])
{
    VirtioPciRegion_t* common = &device->Transport.Regions[VIRTIO_PCI_CAP_COMMON_CFG - 1];
    VirtioPciRegion_t* config = &device->Transport.Regions[VIRTIO_PCI_CAP_DEVICE_CFG - 1];
    uint64_t           before, after, value;
    oserr_t            status;

    // Save the generation so we can detect configuration changes during the read.
    status = VirtioPciRegionRead(
        common, 
        offsetof(VirtioPciCommonConfiguration_t, ConfigGeneration), 
        sizeof(uint8_t), 
        &before
    );
    if (status != OS_EOK) {
        return status;
    }
    for (int i = 0; i < 6; ++i) {
        status = VirtioPciRegionRead(config, i, 1, &value);
        if (status != OS_EOK) {
            return status;
        }
        mac[i] = (uint8_t)value;
    }

    status = VirtioPciRegionRead(
        common,
        offsetof(VirtioPciCommonConfiguration_t, ConfigGeneration), 
        sizeof(uint8_t), 
        &after
    );
    if (status != OS_EOK) {
        return status;
    }
    if (before != after) {
        return OS_EBUSY;
    }
    if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5])) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

/**
 * @brief Read the MAC address and store it in the device.
 *
 * Called once, when the device is created. Clients read the address once per
 * session, so a later change must not reach the receive filter.
 *
 * @param device Device whose features have been negotiated.
 * @return OS_EOK on success, OS_EBUSY if the configuration changed during every
 *         attempt, otherwise a read or MAC address error.
 */
static oserr_t
__ReadMacAddress(
    _InOut_ VirtioNetDevice_t* device)
{
    for (int retry = 0; retry < 8; ++retry) {
        oserr_t status = __ReadMacAddressOnce(device, device->Mac);

        // OS_EBUSY means that the configuration changed during the read. Try
        // again.
        if (status != OS_EBUSY) {
            return status;
        }
    }
    return OS_EBUSY;
}

oserr_t
VirtioNetReadLink(
    _In_  EthernetDevice_t* adapter,
    _Out_ struct PhyLink*   link)
{
    VirtioNetDevice_t* device = adapter->Controller;
    uint64_t           value;
    oserr_t            status;

    // A device without the status field is always connected. The field is read
    // in one access, so the read needs no check of the configuration generation.
    *link = (struct PhyLink) { .Carrier = 1, .FullDuplex = 1 };
    if (!(device->Features & VIRTIO_NET_F_STATUS)) {
        return OS_EOK;
    }

    status = VirtioPciRegionRead(
        &device->Transport.Regions[VIRTIO_PCI_CAP_DEVICE_CFG - 1],
        6,
        sizeof(uint16_t),
        &value
    );
    if (status != OS_EOK) {
        ERROR("virtio-net %u: reading the link state failed: %u", device->BusDevice->Base.Id, status);
        return status;
    }
    if (!(value & 1)) {
        *link = (struct PhyLink) { 0 };
    }
    return OS_EOK;
}

/**
 * @brief Publish the adapter to clients, with the link state it has now.
 *
 * The common code maps every packet slot through the DMA context of the
 * transport. Teardown releases the slots before it closes that context.
 */
static oserr_t
__PublishAdapter(
    _InOut_ VirtioNetDevice_t* device)
{
    uuid_t  deviceId = device->BusDevice->Base.Id;
    oserr_t status;

    // The device writes and reads its header directly in front of each frame.
    // It takes a frame at any address. The checksum offloads are the ones it
    // agreed to. Without a backend that handles them, such as QEMU's user
    // network, it offers none.
    struct EthernetRegistrationConfig config = {
        .MinRxSlots = VIRTIO_NET_MIN_RX_SLOTS,
        .Headroom = sizeof(VirtioNetHeader_t),
        .BufferAlignment = 1,
        .Features = VirtioNetChecksumFeatures(device->Features),
        .Medium = CTT_NETADAPTER_MEDIUM_VIRTUAL
    };

    device->Adapter.Dma = device->Transport.DmaContext;
    status = EthernetRegister(&device->Adapter, deviceId, device->Mac, &config);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: publishing the network adapter failed: %u", deviceId, status);
        return status;
    }

    // The adapter starts out with its link down. The caller holds the adapter
    // lock, so no client sees that. VirtioNetReadLink logs its own failure.
    return EthernetReadConfiguration(&device->Adapter);
}

oserr_t
VirtioNetDeviceCreate(
    _InOut_ VirtioNetDevice_t* device,
    _In_    BusDevice_t*       busDevice)
{
    uuid_t  deviceId = busDevice->Base.Id;
    oserr_t status;

    // Teardown needs these after a failure of any step below.
    device->BusDevice = busDevice;
    device->EventDescriptor = -1;
    device->Adapter.Operations = &g_operations;
    device->Adapter.Controller = device;

    status = VirtioPciTransportInitialize(busDevice, &device->Transport);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: setting up the PCI transport failed: %u", deviceId, status);
        return status;
    }

    status = VirtioPciNegotiateFeatures(
        &device->Transport,
        VIRTIO_NET_FEATURES_WANTED,
        VIRTIO_NET_FEATURES_REQUIRED,
        &device->Features
    );
    if (status != OS_EOK) {
        ERROR("virtio-net %u: negotiating the features failed: %u", deviceId, status);
        return status;
    }

    status = __ReadMacAddress(device);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: reading the MAC address failed: %u", deviceId, status);
        return status;
    }

    status = VirtioNetRegisterInterrupt(device);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: setting up the interrupt failed: %u", deviceId, status);
        return status;
    }

    // The adapter is published last, once everything it can call is in place.
    status = __PublishAdapter(device);
    if (status != OS_EOK) {
        return status;
    }

    NOTICE("virtio-net ready device=%u", deviceId);
    return OS_EOK;
}

oserr_t
VirtioNetDeviceDestroy(
    _InOut_ VirtioNetDevice_t* device)
{
    uuid_t  deviceId = device->BusDevice->Base.Id;
    oserr_t status;

    // Clients must not find the adapter any more, also when a step below fails.
    // Each step does nothing when its work is already done, so another attempt
    // can repeat them all.
    EthernetUnregister(&device->Adapter);

    // The device must have stopped before the interrupt, the packet slots or
    // the queue memory go away.
    status = EthernetQueuesReset(&device->Adapter);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: stopping the device failed: %u", deviceId, status);
        return status;
    }

    // VirtioNetUnregisterInterrupt logs its own failure.
    status = VirtioNetUnregisterInterrupt(device);
    if (status != OS_EOK) {
        return status;
    }

    // The packet slots are unmapped through the DMA context of the transport,
    // so they go before it.
    status = EthernetCleanup(&device->Adapter);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: releasing the adapter state failed: %u", deviceId, status);
        return status;
    }

    status = VirtioPciTransportDestroy(&device->Transport);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: releasing the PCI transport failed: %u", deviceId, status);
    }
    return status;
}
