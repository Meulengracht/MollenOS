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
 * Device setup, configuration reads, and link status updates.
 */

#include <ddk/utils.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "virtio-net.h"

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

static void
__DescribeDevice(
    _InOut_ VirtioNetDevice_t* device)
{
    // Describe the adapter limits reported to clients.
    device->Info = (struct ctt_netadapter_info){
        .port_count = 1,
        .min_version = 3,
        .max_version = 3,
        .framing = CTT_NETADAPTER_FRAMING_ETHERNET,
        .medium = CTT_NETADAPTER_MEDIUM_VIRTUAL,
        .min_mtu = VIRTIO_NET_MTU,
        .max_mtu = VIRTIO_NET_MTU,
        .current_mtu = VIRTIO_NET_MTU,
        .max_frame_size = VIRTIO_NET_FRAME_SIZE,
        .buffer_alignment = 1,
        .max_pools = VIRTIO_NET_POOLS,
        .max_pool_bytes = VIRTIO_NET_POOL_BYTES,
        .max_registered_bytes = 2 * VIRTIO_NET_POOL_BYTES,
        .max_slots_per_pool = VIRTIO_NET_SLOTS,
        .max_queue_pairs = 1,
        .max_segments = 1,
        .max_batch_size = VIRTIO_NET_BATCH,
        .max_pending_batches = VIRTIO_NET_WINDOW,
        .max_outstanding_tx = VIRTIO_NET_SLOTS,
        .max_outstanding_rx = VIRTIO_NET_SLOTS,
        .max_unacked_completions = VIRTIO_NET_JOURNAL,
        .min_rx_slots = 4
    };

    // Start the link sequence at 1.
    device->Link.sequence = 1;
    device->Link.duplex = CTT_NETADAPTER_DUPLEX_UNKNOWN;
}

/**
 * @brief Read the MAC address and link status from the same device configuration.
 * 
 * @param device Device whose configuration is being read.
 * @param mac Output buffer. Must have room for 6 bytes.
 * @param linkUpOut Receives 1 if the link is up, otherwise 0.
 * @return OS_EOK on success, OS_EBUSY if the configuration changed during the
 *         read, otherwise a read or MAC address error.
 */
static oserr_t
__ReadMacAndLinkStatus(
    _InOut_ VirtioNetDevice_t* device,
    _Out_ uint8_t              mac[6],
    _Out_ int*                 linkUpOut)
{
    VirtioPciRegion_t* common = &device->Transport.Regions[VIRTIO_PCI_CAP_COMMON_CFG - 1];
    VirtioPciRegion_t* config = &device->Transport.Regions[VIRTIO_PCI_CAP_DEVICE_CFG - 1];
    uint64_t           before, after, value;
    int                linkUp;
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

    linkUp = 1;
    if (device->Features & VIRTIO_NET_F_STATUS) {
        status = VirtioPciRegionRead(config, 6, 2, &value);
        if (status != OS_EOK) {
            return status;
        }
        linkUp = (value & 1) != 0;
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
    *linkUpOut = linkUp;
    return OS_EOK;
}

oserr_t
VirtioNetReadConfiguration(
    _InOut_ VirtioNetDevice_t* device)
{
    for (int retry = 0; retry < 8; ++retry) {
        enum ctt_netadapter_link_status link;
        oserr_t                         status;
        uint8_t                         mac[6];
        int                             linkUp;
        
        status = __ReadMacAndLinkStatus(device, mac, &linkUp);
        if (status == OS_EBUSY) {
            // The configuration changed during the read. Try again.
            continue;
        } else if (status != OS_EOK) {
            return status;
        }

        // Use the MAC address from the completed configuration read.
        device->Info.permanent_mac = (struct ctt_netadapter_mac){
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
        };
        device->Info.current_mac = device->Info.permanent_mac;
        
        link = linkUp ? CTT_NETADAPTER_LINK_STATUS_UP : CTT_NETADAPTER_LINK_STATUS_DOWN;
        if (device->Link.status != link) {
            // Advance the sequence for this change and notify the active session.
            if (device->Link.sequence == UINT64_MAX) {
                // wtf??
                return OS_EOVERFLOW;
            }
            
            device->Link.sequence++;
            device->Link.status = link;
            if (device->Session.Active) {
                ctt_netadapter_event_link_changed_single(
                    VirtioNetServer(),
                    device->Session.Owner,
                    &device->Session.Identity,
                    &device->Link
                );
            }
        }
        return OS_EOK;
    }
    return OS_EBUSY;
}

void
VirtioNetBusDeviceDestroy(
        _In_ BusDevice_t* busDevice)
{
    // from_sys_device allocates each identification string separately.
    // Free the strings before freeing the bus descriptor.
    if (busDevice == NULL) {
        return;
    }
    
    free(busDevice->Base.Identification.Description);
    free(busDevice->Base.Identification.Manufacturer);
    free(busDevice->Base.Identification.Product);
    free(busDevice->Base.Identification.Revision);
    free(busDevice->Base.Identification.Serial);
    free(busDevice);
}

oserr_t
VirtioNetMetadataAddress(
    _In_  VirtioNetDevice_t* device,
    _In_  size_t             offset,
    _Out_ uint64_t*          addressOut)
{
    // Each cell must fit within one DMA segment. The segments are saved during
    // device creation, so packet submission can use them without mapping again.
    for (uint32_t index = 0; index < device->MetadataSegmentCount; index++) {
        if (offset < device->MetadataSegments[index].Length) {
            if (device->MetadataSegments[index].Length - offset < VIRTIO_NET_METADATA_STRIDE) {
                return OS_ENOTSUPPORTED;
            }

            *addressOut = device->MetadataSegments[index].Address + offset;
            return OS_EOK;
        }
        offset -= device->MetadataSegments[index].Length;
    }
    return OS_EINVALPARAMS;
}

VirtioNetDevice_t*
VirtioNetDeviceCreate(
        _In_ BusDevice_t* busDevice)
{
    VirtioNetDevice_t* device = calloc(1, sizeof(*device));
    oserr_t            status;
    size_t             offset;
    uint64_t           metadataAddress;
    
    if (device == NULL) {
        VirtioNetBusDeviceDestroy(busDevice);
        return NULL;
    }
    
    device->BusDevice = busDevice;
    device->EventDescriptor = -1;
    ELEMENT_INIT(&device->Header, (void*)(uintptr_t)busDevice->Base.Id, device);
    
    __DescribeDevice(device);

    status = VirtioPciTransportInitialize(busDevice, &device->Transport);
    if (status != OS_EOK) {
        goto error;
    }
    status = VirtioPciNegotiateFeatures(
        &device->Transport,
        VIRTIO_NET_FEATURES_WANTED,
        VIRTIO_NET_FEATURES_REQUIRED,
        &device->Features
    );
    if (status != OS_EOK) {
        goto error;
    }

    // Offer the checksum offloads the device agreed to. Without a backend
    // that handles them, such as QEMU's user network, the device offers none.
    device->Info.supported_features = VirtioNetChecksumFeatures(device->Features);
    
    status = VirtioNetReadConfiguration(device);
    if (status != OS_EOK) {
        goto error;
    }
    
    // Reserve one cache-line-sized cell for each pool slot. It holds the Virtio
    // header and zero-filled TX padding for that slot, and is kept private from netd.
    status = DMAAllocate(
        device->Transport.DmaContext,
        &(struct DMARequirements) {
            .Length = VIRTIO_NET_POOLS * VIRTIO_NET_SLOTS * VIRTIO_NET_METADATA_STRIDE,
            .Alignment = VIRTIO_NET_METADATA_STRIDE
        },
        &device->Metadata
    );
    if (status != OS_EOK) {
        goto error;
    }

    device->MetadataSegments = DMABufferSegments(device->Metadata, &device->MetadataSegmentCount);

    // The allocation may span several DMA segments. Each cell must fit within
    // one segment, so check all cells before the device can be used.
    for (offset = 0; offset < DMABufferSize(device->Metadata); offset += VIRTIO_NET_METADATA_STRIDE) {
        status = VirtioNetMetadataAddress(device, offset, &metadataAddress);
        if (status != OS_EOK) {
            ERROR("virtio-net metadata cell at %zu crosses a DMA segment", offset);
            goto error;
        }
    }

    status = VirtioNetRegisterInterrupt(device);
    if (status != OS_EOK) {
        goto error;
    }
    
    NOTICE("virtio-net ready device=%u", busDevice->Base.Id);
    return device;
error:
    ERROR("virtio-net initialization failed: %u", status);
    status = VirtioNetDeviceDestroy(device);
    if (status != OS_EOK) {
        VirtioNetRetainDevice(device);
    }
    return NULL;
}

oserr_t
VirtioNetDeviceDestroy(
        _In_ VirtioNetDevice_t* device)
{
    oserr_t status;

    if (device == NULL) {
        return OS_EOK;
    }
    
    if (device->Transport.Device != NULL && !device->Transport.Closing) {
        status = VirtioNetQueuesReset(device);
        if (status != OS_EOK) {
            ERROR("virtio-net queues reset failed: %u", status);
            return status;
        }
    }
    
    status = VirtioNetUnregisterInterrupt(device);
    if (status != OS_EOK) {
        return status;
    }

    status = VirtioNetPoolsDetach(device);
    if (status != OS_EOK) {
        return status;
    }

    status = DMAFree(&device->Metadata);
    if (status != OS_EOK) {
        return status;
    }

    status = VirtioPciTransportDestroy(&device->Transport);
    if (status != OS_EOK) {
        return status;
    }
    
    free(device->Closed);
    VirtioNetBusDeviceDestroy(device->BusDevice);
    free(device);
    return OS_EOK;
}
