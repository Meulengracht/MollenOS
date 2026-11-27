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
 * The resource requests of an RP1 child device: its register resources,
 * firmware node description and Ethernet configuration, its preparation,
 * clock rates and the reset of its PHY (Rp1ChildResourceControl).
 * Rp1ChildResourcesDestroy releases the registered resources once every user
 * of the child has stopped.
 */

#include <bus/rp1/bus.h>
#include <bus/rp1/child.h>
#include <bus/rp1/ethernet.h>
#include <bus/rp1/serial.h>
#include <bus/pci/device.h>
#include <core/io.h>
#include <firmware/bindings/ethernet.h>
#include <firmware/tree/node.h>
#include <ddk/utils.h>
#include <string.h>

// Copies one window of the child's firmware node description to the driver.
// This reads firmware data only, so it is allowed before DevicePrepare, the
// same as on the platform bus. The driver decodes the bindings itself.
static oserr_t
__Rp1FirmwareNodeRequest(
    _In_    struct Rp1Child* child,
    _InOut_ void*            buffer,
    _In_    size_t           length)
{
    struct DeviceFirmwareNodeRequest* request = buffer;
    oserr_t                           status;

    if (buffer == NULL || length != sizeof(struct DeviceFirmwareNodeRequest)) {
        ERROR("__Rp1FirmwareNodeRequest: device %u has invalid buffer %p length %zu, expected %zu",
              child->DeviceId, buffer, length, sizeof(struct DeviceFirmwareNodeRequest));
        return OS_EINVALPARAMS;
    }

    if (request->Reserved != 0) {
        ERROR("__Rp1FirmwareNodeRequest: device %u request has reserved value 0x%x",
              child->DeviceId, request->Reserved);
        return OS_EINVALPARAMS;
    }

    // The answer goes back in the same buffer. Clear what the driver sent,
    // so bytes past the copied window are zero.
    memset(&request->Data[0], 0, sizeof(request->Data));
    status = FdtNodeDescriptionRead(
        child->Bus->Host->Tree,
        child->Firmware.NodeOffset,
        request->Offset,
        &request->Data[0],
        sizeof(request->Data),
        &request->Length,
        &request->Count
    );
    if (status != OS_EOK) {
        ERROR("__Rp1FirmwareNodeRequest: device %u node %u description at offset %u could not be read (%u)",
              child->DeviceId, child->Firmware.NodeOffset, request->Offset, status);
    }
    return status;
}

// Answers an Ethernet configuration query from the firmware description.
// Allowed before Ethernet is prepared, since clock setup needs the same
// wiring information.
static oserr_t
__Rp1EthernetConfigRequest(
    _In_  struct Rp1Child* child,
    _Out_ void*            buffer,
    _In_  size_t           length)
{
    if (buffer == NULL || length != sizeof(struct DeviceEthernetConfiguration)) {
        return OS_EINVALPARAMS;
    }
    return FdtEthernetConfiguration(child->Bus->Host->Tree, child->Firmware.NodeOffset, buffer);
}

// Records the preparation state of a child other than GEM, which the start
// and stop checks use. Changes no hardware. Stop stays available while the
// bus is shutting down. Prepare and start are refused then, as for GEM.
static oserr_t
__Rp1ChildStageRequest(
    _In_ struct Rp1Child* child,
    _In_ const void*      buffer,
    _In_ size_t           length)
{
    enum DeviceStage stage;

    // For children other than GEM, only record preparation state here for
    // the start and stop checks. These requests do not change hardware.
    if (buffer == NULL || length != sizeof(enum DeviceStage)) {
        ERROR("__Rp1ChildStageRequest: device %u invalid stage buffer %p, length %zu, expected %zu",
              child->DeviceId, buffer, length, sizeof(enum DeviceStage));
        return OS_EINVALPARAMS;
    }

    // The child driver must halt its peripheral before DeviceStop. RP1 bus
    // mastering stays enabled because other children may still use DMA.
    stage = *(const enum DeviceStage*)buffer;
    if (stage == DeviceStop) {
        child->Resources.State = Rp1ChildNotPrepared;
        return OS_EOK;
    }

    if (Rp1BusIsShuttingDown(child->Bus)) {
        TRACE("__Rp1ChildStageRequest: device %u bus is shutting down", child->DeviceId);
        return OS_EBUSY;
    }

    if (stage == DevicePrepare) {
        child->Resources.State = Rp1ChildPrepared;
        return OS_EOK;
    }

    if (stage == DeviceStart) {
        if (child->Resources.State != Rp1ChildPrepared) {
            WARNING("__Rp1ChildStageRequest: device %u cannot start before DevicePrepare",
                    child->DeviceId);
            return OS_EBUSY;
        }
        return OS_EOK;
    }

    ERROR("__Rp1ChildStageRequest: device %u unknown stage %u",
          child->DeviceId, stage);
    return OS_EINVALPARAMS;
}

// Creates the child's register resources and copies them, with the parent
// PCI identity, to buffer. Resources created before an error stay recorded,
// and a later request continues from there.
static oserr_t
__Rp1ChildResourcesRequest(
    _In_  struct Rp1Child* child,
    _Out_ void*            buffer,
    _In_  size_t           length)
{
    struct DeviceResources*  resources = &child->Resources.Published;
    const PciNativeHeader_t* parent;
    oserr_t                  status;

    if (buffer == NULL || length != sizeof(struct DeviceResources)) {
        ERROR("__Rp1ChildResourcesRequest: device %u invalid resource buffer %p, length %zu, expected %zu",
              child->DeviceId, buffer, length, sizeof(struct DeviceResources));
        return OS_EINVALPARAMS;
    }

    if (child->Firmware.RegisterCount > DEVICE_MAX_REGISTERS) {
        ERROR("__Rp1ChildResourcesRequest: device %u has %u registers, limit is %u",
              child->DeviceId, child->Firmware.RegisterCount, (unsigned int)DEVICE_MAX_REGISTERS);
        return OS_ENOTSUPPORTED;
    }

    // Resources created before an error stay recorded for retry or destruction.
    // Skip them when a later query resumes setup.
    for (unsigned int i = 0; i < child->Firmware.RegisterCount; i++) {
        const struct FdtRp1Range* range;
        
        if (resources->Registers[i].Id != UUID_INVALID) {
            continue;
        }

        range = &child->Firmware.Registers[i];
        status = DmIoCreateMemory(
            &resources->Registers[i],
            range->Base,
            range->Length
        );
        if (status != OS_EOK) {
            ERROR("__Rp1ChildResourcesRequest: device %u could not create memory register %u (%u)",
                  child->DeviceId, i, status);
            return status;
        }
    }

    parent = child->Bus->Parent->Header;
    resources->ParentPci.VendorId = parent->VendorId;
    resources->ParentPci.ProductId = parent->DeviceId;
    resources->ParentPci.Revision = parent->Revision;
    resources->Count = child->Firmware.RegisterCount;

    *(struct DeviceResources*)buffer = *resources;
    return OS_EOK;
}

// Sorts a resource, stage, clock rate, firmware node or Ethernet request to
// its handler. Call with the bus lock held. GEM stage, PHY reset and clock
// rate requests go to Rp1EthernetControl, which needs clock setup and reset
// checks. UART stage and clock rate requests go to Rp1SerialControl, which
// sets up clk_uart and the UART pins. A PHY reset or clock rate request for
// another child is not supported. Every child answers firmware node requests.
oserr_t
Rp1ChildResourceControl(
    _InOut_ struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    // Resource and stage requests stay available while removal is prepared,
    // so a driver can still stop its device and release its setup. The stage
    // handlers refuse DevicePrepare and DeviceStart once the bus is shutting
    // down: Rp1EthernetControl for GEM, __Rp1ChildStageRequest for the others.
    if (!Rp1BusIsSetUp(child->Bus)) {
        WARNING("Rp1ChildResourceControl: device %u bus is not ready for request 0x%x",
                child->DeviceId, request);
        return OS_EBUSY;
    }

    switch (request) {
        case OSIOCTLREQUEST_ETHERNET_CONFIG:
            return __Rp1EthernetConfigRequest(child, buffer, length);

        case OSIOCTLREQUEST_ETHERNET_PHY_RESET:
            if (Rp1EthernetIsDevice(child)) {
                return Rp1EthernetControl(child, principal, request, buffer, length);
            }
            break;

        case OSIOCTLREQUEST_DEVICE_SET_STAGE:
            if (Rp1EthernetIsDevice(child)) {
                return Rp1EthernetControl(child, principal, request, buffer, length);
            }
            if (Rp1SerialIsDevice(child)) {
                return Rp1SerialControl(child, principal, request, buffer, length);
            }
            return __Rp1ChildStageRequest(child, buffer, length);

        // Only UART and GEM children have clocks whose rates deviced knows.
        case OSIOCTLREQUEST_CLOCK_RATE:
            if (Rp1EthernetIsDevice(child)) {
                return Rp1EthernetControl(child, principal, request, buffer, length);
            }
            if (Rp1SerialIsDevice(child)) {
                return Rp1SerialControl(child, principal, request, buffer, length);
            }
            break;

        case OSIOCTLREQUEST_FIRMWARE_NODE:
            return __Rp1FirmwareNodeRequest(child, buffer, length);

        case OSIOCTLREQUEST_DEVICE_RESOURCES:
            return __Rp1ChildResourcesRequest(child, buffer, length);

        default:
            break;
    }

    TRACE("Rp1ChildResourceControl: device %u unsupported request 0x%x",
          child->DeviceId, request);
    return OS_ENOTSUPPORTED;
}

oserr_t
Rp1ChildResourcesDestroy(
    _InOut_ struct Rp1Child* child)
{
    oserr_t status;

    // Before destroying the child's public handles, restore the Ethernet and
    // UART clock and GPIO settings. If cleanup fails, keep the child so it
    // can be retried.
    status = Rp1EthernetRelease(child);
    if (status != OS_EOK) {
        return status;
    }

    status = Rp1SerialRelease(child);
    if (status != OS_EOK) {
        return status;
    }
    
    status = DmIoDestroy(child->Resources.Published.Registers, DEVICE_MAX_REGISTERS);
    if (status != OS_EOK) {
        ERROR("Rp1ChildResourcesDestroy: device %u could not destroy registered resources (%u)",
              child->DeviceId, status);
        return status;
    }
    return OS_EOK;
}
