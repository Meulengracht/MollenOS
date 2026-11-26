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
 * The device operations of a platform device, which the device manager calls
 * for each request to the device. __PlatformControl takes the bus lock and
 * sorts a request to the file that handles it: clock.c, supply.c, ethernet.c,
 * interrupts.c or prepare.c in this folder, or controller/controller.c. The
 * device's resources and its firmware node description are answered here.
 * PlatformBusPublish (lifecycle/bus.c) registers every device with these
 * operations.
 */

#include <ddk/utils.h>
#include <core/io.h>
#include <firmware/bindings/ethernet.h>
#include <firmware/tree/node.h>
#include <string.h>

#include <bus/platform/records.h>
#include <bus/platform/requests/clock.h>
#include <bus/platform/controller/controller.h>
#include <bus/platform/requests/device.h>
#include <bus/platform/requests/dma.h>
#include <bus/platform/requests/ethernet.h>
#include <bus/platform/requests/interrupts.h>
#include <bus/platform/requests/prepare.h>
#include <bus/platform/requests/supply.h>

static oserr_t
__PlatformAddReference(
    _In_ void* context)
{
    struct PlatformEntry* entry = context;
    struct PlatformBus*   bus = entry->Bus;
    oserr_t               status = OS_EOK;

    // References keep the saved records and I/O handles available to drivers.
    // Hold the lock while checking removal and updating the count, so removal
    // cannot start between these two operations.
    usched_mtx_lock(&bus->Lock);
    if (bus->State == PlatformBusRemoving) {
        // Reject new references once removal starts, since the saved records
        // may be destroyed.
        TRACE("__PlatformAddReference: node %u bus %u is being removed",
              entry->Firmware.FirmwareNode, bus->DeviceId);
        status = OS_EBUSY;
    } else {
        atomic_fetch_add(&bus->References, 1);
    }
    usched_mtx_unlock(&bus->Lock);
    return status;
}

static void
__PlatformRelease(
    _In_ void* context)
{
    struct PlatformEntry* entry = context;

    // The device is gone from the registry. If it worked as a GPIO or clock
    // controller, end that now, so no more requests go to its driver. Then
    // release what a driver that never called DeviceStop left prepared.
    usched_mtx_lock(&entry->Bus->Lock);
    PlatformControllerEnd(entry);
    PlatformPreparationEnd(entry);
    usched_mtx_unlock(&entry->Bus->Lock);

    // Saved IDs and I/O handles stay with the bus until PlatformBusDestroy succeeds.
    atomic_fetch_sub(&entry->Bus->References, 1);
}

// Creates the memory handles of the device's register ranges and copies
// the resource list to buffer. Handles made before a failure stay in the
// inventory, and a later request continues from there.
static oserr_t
__PlatformResources(
    _InOut_ struct PlatformEntry* entry,
    _Out_   void*                 buffer,
    _In_    size_t                length)
{
    const struct PlatformRegister* range;
    oserr_t                        status;

    if (buffer == NULL || length != sizeof(struct DeviceResources)) {
        ERROR("__PlatformResources: node %u has invalid resources buffer %p length %zu (%u)",
              entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // A previous request may have created some or all of the memory handles.
    // Skip those ranges so repeated requests use the same handles, including
    // when an earlier request failed partway through.
    for (unsigned int i = 0; i < entry->Firmware.RegisterCount; i++) {
        if (entry->Resources.Registers[i].Id != UUID_INVALID) {
            continue;
        }

        range = &entry->Firmware.Registers[i];
        status = DmIoCreateMemory(
            &entry->Resources.Registers[i],
            range->Base,
            range->Length
        );
        if (status != OS_EOK) {
            ERROR("__PlatformResources: node %u register %u memory creation failed (%u)",
                  entry->Firmware.FirmwareNode, i, status);
            // Keep earlier handles in the inventory for retry or cleanup.
            return status;
        }
    }

    // All ranges must have handles before the resource list is returned.
    entry->Resources.Count = entry->Firmware.RegisterCount;
    *(struct DeviceResources*)buffer = entry->Resources;
    return OS_EOK;
}

static oserr_t
__PlatformFirmwareNode(
    _In_    struct PlatformEntry* entry,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    struct DeviceFirmwareNodeRequest* request = buffer;
    oserr_t                           status;

    if (buffer == NULL || length != sizeof(struct DeviceFirmwareNodeRequest)) {
        ERROR("__PlatformFirmwareNode: node %u has invalid buffer %p length %zu (%u)",
              entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (request->Reserved != 0) {
        ERROR("__PlatformFirmwareNode: node %u request has reserved value 0x%x (%u)",
              entry->Firmware.FirmwareNode, request->Reserved, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // The answer goes back in the same buffer. Clear what the driver sent,
    // so bytes past the copied window are zero.
    memset(&request->Data[0], 0, sizeof(request->Data));
    status = FdtNodeDescriptionRead(
        entry->Bus->Tree,
        entry->Firmware.FirmwareNode,
        request->Offset,
        &request->Data[0],
        sizeof(request->Data),
        &request->Length,
        &request->Count
    );
    if (status != OS_EOK) {
        ERROR("__PlatformFirmwareNode: node %u description at offset %u could not be read (%u)",
              entry->Firmware.FirmwareNode, request->Offset, status);
    }
    return status;
}

// Reads the Ethernet configuration from firmware. This changes no hardware,
// so drivers can query the wiring before preparing the device.
static oserr_t
__PlatformEthernetConfig(
    _In_  struct PlatformEntry* entry,
    _Out_ void*                 buffer,
    _In_  size_t                length)
{
    oserr_t status;

    if (buffer == NULL || length != sizeof(struct DeviceEthernetConfiguration)) {
        ERROR("__PlatformEthernetConfig: node %u has invalid Ethernet buffer %p length %zu (%u)",
              entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    status = FdtEthernetConfiguration(
        entry->Bus->Tree,
        entry->Firmware.FirmwareNode,
        buffer
    );
    if (status != OS_EOK) {
        ERROR("__PlatformEthernetConfig: node %u Ethernet configuration could not be read (%u)",
              entry->Firmware.FirmwareNode, status);
    }
    return status;
}

// Checks the buffer of a stage request and passes the stage on to
// PlatformDeviceSetStage.
static oserr_t
__PlatformSetStage(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    const void*           buffer,
    _In_    size_t                length)
{
    if (buffer == NULL || length != sizeof(enum DeviceStage)) {
        ERROR("__PlatformSetStage: node %u has invalid stage buffer %p length %zu (%u)",
              entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }
    return PlatformDeviceSetStage(
        entry,
        principal,
        *(const enum DeviceStage*)buffer
    );
}

// Sorts a request to its handler. Call with the bus lock held. Each handler
// checks its own buffer size before reading the contents.
static oserr_t
__PlatformRequest(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    enum OSIOCtlRequest   request,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    switch (request) {
        case OSIOCTLREQUEST_DEVICE_RESOURCES:
            return __PlatformResources(entry, buffer, length);
        case OSIOCTLREQUEST_ETHERNET_CONFIG:
            return __PlatformEthernetConfig(entry, buffer, length);
        // Like the Ethernet configuration, this reads firmware data only.
        case OSIOCTLREQUEST_FIRMWARE_NODE:
            return __PlatformFirmwareNode(entry, buffer, length);
        case OSIOCTLREQUEST_SUPPLY_CONTROL:
            return PlatformSupplyControl(entry, principal, buffer, length);
        case OSIOCTLREQUEST_CLOCK_RATE:
            return PlatformClockRate(entry, principal, buffer, length);
        case OSIOCTLREQUEST_ETHERNET_PHY_RESET:
            return PlatformEthernetReset(entry, principal, buffer, length);
        case OSIOCTLREQUEST_DEVICE_SET_STAGE:
            return __PlatformSetStage(entry, principal, buffer, length);
        case OSIOCTLREQUEST_INTERRUPT_QUERY:
            return PlatformInterruptQuery(entry, buffer, length);
        case OSIOCTLREQUEST_INTERRUPT_CONTROL:
            return PlatformInterruptControl(entry, principal, buffer, length);
        case OSIOCTLREQUEST_CONTROLLER_ENABLE:
        case OSIOCTLREQUEST_CONTROLLER_DISABLE:
            return PlatformControllerControl(entry, principal, request, buffer, length);
        default:
            TRACE("__PlatformRequest: node %u request %u is not supported",
                  entry->Firmware.FirmwareNode, request);
            return OS_ENOTSUPPORTED;
    }
}

// Runs a device request under the bus lock. Requests are refused while the
// bus is being removed. Afterwards, controllers that ended and have no users
// left are freed.
static oserr_t
__PlatformControl(
    _In_    void*               context,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    struct PlatformEntry* entry = context;
    struct PlatformBus*   bus = entry->Bus;
    oserr_t               status;

    // Hold the bus lock while reading or changing saved device state. Requests
    // must be serialized with each other and with publication and removal.
    usched_mtx_lock(&bus->Lock);
    if (bus->State == PlatformBusRemoving) {
        TRACE("__PlatformControl: node %u bus %u request %u rejected during removal",
              entry->Firmware.FirmwareNode, bus->DeviceId, request);
        status = OS_EBUSY;
    } else {
        status = __PlatformRequest(entry, principal, request, buffer, length);
    }

    // Preparing or stopping a device may have ended a controller whose driver
    // stopped answering. Free such records once their last user is gone.
    PlatformControllerCollect(bus);
    usched_mtx_unlock(&bus->Lock);
    return status;
}

const DmDeviceBusOperations_t g_platformDeviceOperations = {
    .DescribeDma = PlatformDescribeDma,
    .PrepareDma = PlatformPrepareDma,
    .ReleaseDma = PlatformReleaseDma,
    .AddReference = __PlatformAddReference,
    .Release = __PlatformRelease,
    .Control = __PlatformControl
};
