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
 *
 * Preparation goes through the dependency layer (dependency/consumer). Only
 * the UARTs and the Ethernet MAC have a dependency plan there: their clocks
 * and pin states, which the owners in clocks.c and pins.c switch. Every
 * other child keeps what the firmware set up, so its preparation acquires
 * nothing and only records which process prepared it.
 */

#include <bus/rp1/bus.h>
#include <bus/rp1/child.h>
#include <bus/rp1/ethernet.h>
#include <bus/rp1/registers.h>
#include <bus/rp1/runtime.h>
#include <bus/rp1/serial.h>
#include <bus/pci/device.h>
#include <core/io.h>
#include <dependency/consumer/consumer.h>
#include <dependency/owners.h>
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

// Tells whether deviced sets up the dependencies of a child: its clocks and
// pin states. That is the case for the UARTs and the Ethernet MAC.
static int
__Rp1ChildHasPlan(
    _In_ const struct Rp1Child* child)
{
    return Rp1EthernetIsDevice(child) || Rp1SerialIsDevice(child);
}

oserr_t
Rp1ChildDependenciesCollect(
    _InOut_ struct Rp1Child* child)
{
    oserr_t status;

    // RP1 itself is started by its bus, so the plan holds only what the
    // child's own node names.
    child->Consumer.Tree = child->Bus->Host->Tree;
    child->Consumer.Node = child->Firmware.NodeOffset;
    child->Consumer.Name = child->Firmware.Name;
    child->Consumer.PlanScope = DmConsumerPlanOwnNode;
    if (!__Rp1ChildHasPlan(child)) {
        return OS_EOK;
    }

    // A plan that does not decode is kept as such. DevicePrepare reports it.
    status = DmConsumerPlanCollect(&child->Consumer);
    if (status != OS_EOK) {
        ERROR("Rp1ChildDependenciesCollect: node %u could not store its dependency plan (%u)",
              child->Firmware.NodeOffset, status);
        return status;
    }
    return OS_EOK;
}

int
Rp1ChildHoldsDependencies(
    _In_ const struct Rp1Child* child)
{
    return child->Consumer.PlanCount != 0 && child->Consumer.Preparation != NULL;
}

oserr_t
Rp1ChildRequirePrepared(
    _In_ const struct Rp1Child* child,
    _In_ uuid_t                 principal)
{
    // Other RP1 children need no preparation for DMA or interrupts.
    if (!__Rp1ChildHasPlan(child)) {
        return OS_EOK;
    }

    // A bus that is shutting down, or a device that is not prepared yet, is a
    // normal answer. The driver prepares first.
    if (Rp1BusIsShuttingDown(child->Bus)) {
        TRACE("Rp1ChildRequirePrepared: device %u bus is shutting down", child->DeviceId);
        return OS_EBUSY;
    }

    // A MAC whose PHY reset failed counts as not prepared until its driver
    // prepares it again.
    if (!Rp1BusIsSetUp(child->Bus) || !DmConsumerIsPrepared(&child->Consumer) ||
        Rp1EthernetResetFailed(child)) {
        TRACE("Rp1ChildRequirePrepared: device %u is not prepared", child->DeviceId);
        return OS_EBUSY;
    }

    // Internal queries may omit the process ID. Requests from a driver must
    // come from the process that prepared the device.
    if (principal != UUID_INVALID && !DmConsumerIsPreparedBy(&child->Consumer, principal)) {
        WARNING("Rp1ChildRequirePrepared: device %u was prepared by another process than %u",
                child->DeviceId, principal);
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

// Tells whether DMA references or an interrupt source still use the child.
// Disabling an interrupt leaves its reservation in place.
static int
__Rp1ChildInUse(
    _In_ const struct Rp1Child* child)
{
    if (child->Resources.DmaReferences != 0) {
        return 1;
    }
    return Rp1RuntimeChildHoldsSource(child);
}

// The CheckIdle entry of the RP1 bus, see struct DmConsumerStageChecks. The
// driver must release its DMA buffers and interrupt sources before the
// clocks can be restored, or a late interrupt would reach a device without
// a clock. A child without a plan has no clock that could be taken away.
static oserr_t
__StageCheckIdle(
    _In_ void*            context,
    _In_ enum DeviceStage stage)
{
    struct Rp1Child* child = context;

    if (child->Consumer.PlanCount == 0) {
        return OS_EOK;
    }

    if (__Rp1ChildInUse(child)) {
        WARNING("__StageCheckIdle: device %u stage %u still holds %u DMA references or an interrupt source (%u)",
                child->DeviceId, stage, child->Resources.DmaReferences, OS_EBUSY);
        return OS_EBUSY;
    }
    return OS_EOK;
}

// The CheckPrepare entry of the RP1 bus. The clock and pin registers used by
// the owners are only known for C0, and the firmware description of a UART
// or MAC must have the layout the owners and drivers rely on. The chip ID is
// read when the runtime starts, which happens before any child is prepared.
static oserr_t
__StageCheckPrepare(
    _In_ void* context)
{
    struct Rp1Child* child = context;

    if (!__Rp1ChildHasPlan(child)) {
        return OS_EOK;
    }

    if (child->Bus->ChipId != RP1_CHIP_ID_C0) {
        WARNING("__StageCheckPrepare: device %u RP1 chip ID 0x%x is not supported, 0x%x (C0) is",
                child->DeviceId, child->Bus->ChipId, RP1_CHIP_ID_C0);
        return OS_ENOTSUPPORTED;
    }

    if (Rp1EthernetIsDevice(child)) {
        return Rp1EthernetCheckPrepare(child);
    }
    return Rp1SerialCheckPrepare(child);
}

// Stops a child: releases its dependencies, then puts the PHY reset line of
// a MAC back. A failure keeps what is left for the next stop request.
static oserr_t
__Rp1ChildStop(
    _InOut_ struct Rp1Child*                    child,
    _In_    uuid_t                              principal,
    _In_    const struct DmConsumerStageChecks* checks)
{
    oserr_t status;

    // DmConsumerSetStage logs its own failures.
    DmDependencyLock();
    status = DmConsumerSetStage(&child->Consumer, principal, DeviceStop, checks);
    DmDependencyUnlock();
    if (status != OS_EOK) {
        return status;
    }

    status = Rp1EthernetResetRelease(child);
    if (status != OS_EOK) {
        ERROR("__Rp1ChildStop: device %u PHY reset line could not be restored (%u)", child->DeviceId, status);
        return status;
    }
    return OS_EOK;
}

// Handles a DeviceStop, DeviceStart or DevicePrepare request. Stop stays
// available while the bus shuts down, so a driver can release its setup.
// Prepare and start are refused then. The child driver must halt its
// peripheral before DeviceStop. RP1 bus mastering stays enabled because
// other children may still use DMA.
static oserr_t
__Rp1ChildStageRequest(
    _InOut_ struct Rp1Child* child,
    _In_    uuid_t           principal,
    _In_    const void*      buffer,
    _In_    size_t           length)
{
    const struct DmConsumerStageChecks checks = {
        .CheckIdle = __StageCheckIdle,
        .CheckPrepare = __StageCheckPrepare,
        .Context = child
    };
    enum DeviceStage stage;
    oserr_t          status;

    if (buffer == NULL || length != sizeof(enum DeviceStage)) {
        ERROR("__Rp1ChildStageRequest: device %u invalid stage buffer %p, length %zu, expected %zu",
              child->DeviceId, buffer, length, sizeof(enum DeviceStage));
        return OS_EINVALPARAMS;
    }

    stage = *(const enum DeviceStage*)buffer;
    if (stage == DeviceStop) {
        return __Rp1ChildStop(child, principal, &checks);
    }

    if (Rp1BusIsShuttingDown(child->Bus)) {
        TRACE("__Rp1ChildStageRequest: device %u bus is shutting down", child->DeviceId);
        return OS_EBUSY;
    }

    // A failed PHY reset left the MAC unusable. It cannot start, and a new
    // prepare first undoes the old one, the reset line included.
    if (Rp1EthernetResetFailed(child)) {
        if (stage == DeviceStart) {
            TRACE("__Rp1ChildStageRequest: device %u start after a failed PHY reset", child->DeviceId);
            return OS_EBUSY;
        }

        if (stage == DevicePrepare) {
            status = __Rp1ChildStop(child, principal, &checks);
            if (status != OS_EOK) {
                return status;
            }
        }
    }

    // DmConsumerSetStage logs its own failures.
    DmDependencyLock();
    status = DmConsumerSetStage(&child->Consumer, principal, stage, &checks);
    DmDependencyUnlock();
    return status;
}

// Answers a clock rate request of a UART or MAC driver from the owner of the
// clock. A MAC whose PHY reset failed counts as not prepared.
static oserr_t
__Rp1ChildClockRateRequest(
    _InOut_ struct Rp1Child* child,
    _In_    uuid_t           principal,
    _InOut_ void*            buffer,
    _In_    size_t           length)
{
    oserr_t status;

    if (Rp1EthernetResetFailed(child)) {
        TRACE("__Rp1ChildClockRateRequest: device %u clock rate after a failed PHY reset", child->DeviceId);
        return OS_EBUSY;
    }

    // DmConsumerClockRate logs its own failures.
    DmDependencyLock();
    status = DmConsumerClockRate(&child->Consumer, principal, buffer, length);
    DmDependencyUnlock();
    return status;
}

// Pulses the PHY reset line of a prepared MAC for its driver.
static oserr_t
__Rp1ChildPhyResetRequest(
    _InOut_ struct Rp1Child* child,
    _In_    uuid_t           principal,
    _In_    const void*      buffer,
    _In_    size_t           length)
{
    oserr_t status;

    if (Rp1BusIsShuttingDown(child->Bus)) {
        TRACE("__Rp1ChildPhyResetRequest: device %u bus is shutting down", child->DeviceId);
        return OS_EBUSY;
    }

    if (buffer == NULL || length != sizeof(uint32_t) || *(const uint32_t*)buffer != 0) {
        WARNING("__Rp1ChildPhyResetRequest: device %u PHY reset request has an invalid argument (length %zu)",
                child->DeviceId, length);
        return OS_EINVALPARAMS;
    }

    // DmConsumerRequirePreparedBy logs why a request is refused.
    status = DmConsumerRequirePreparedBy(&child->Consumer, principal, "PHY reset");
    if (status != OS_EOK) {
        return status;
    }

    if (Rp1EthernetResetFailed(child)) {
        TRACE("__Rp1ChildPhyResetRequest: device %u PHY reset after a failed one", child->DeviceId);
        return OS_EBUSY;
    }

    // Rp1EthernetResetPhy logs its own failures.
    return Rp1EthernetResetPhy(child);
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
// its handler. Call with the bus lock held. A PHY reset is for the GEM only,
// and a clock rate request for the GEM and the UARTs, whose clocks the
// owners in clocks.c start. Every child answers firmware node requests.
oserr_t
Rp1ChildResourceControl(
    _InOut_ struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    // Resource and stage requests stay available while removal is prepared,
    // so a driver can still stop its device and release its setup.
    // __Rp1ChildStageRequest refuses DevicePrepare and DeviceStart once the
    // bus is shutting down.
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
                return __Rp1ChildPhyResetRequest(child, principal, buffer, length);
            }
            break;

        case OSIOCTLREQUEST_DEVICE_SET_STAGE:
            return __Rp1ChildStageRequest(child, principal, buffer, length);

        // Only UART and GEM children have clocks that deviced starts.
        case OSIOCTLREQUEST_CLOCK_RATE:
            if (__Rp1ChildHasPlan(child)) {
                return __Rp1ChildClockRateRequest(child, principal, buffer, length);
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

    // Before destroying the child's public handles, give back the clocks and
    // pin states of a driver that never called DeviceStop. A child that still
    // has DMA or interrupt users keeps them, and so does one whose release
    // fails. Keep the child then, so that the call can be repeated.
    if (child->Consumer.Preparation != NULL) {
        if (child->Consumer.PlanCount != 0 && __Rp1ChildInUse(child)) {
            WARNING("Rp1ChildResourcesDestroy: device %u still holds %u DMA references or an interrupt source",
                    child->DeviceId, child->Resources.DmaReferences);
            return OS_EBUSY;
        }

        DmDependencyLock();
        status = DmConsumerRelease(&child->Consumer);
        DmDependencyUnlock();
        if (status != OS_EOK) {
            ERROR("Rp1ChildResourcesDestroy: device %u dependencies could not be released (%u)",
                  child->DeviceId, status);
            return status;
        }
    }

    status = Rp1EthernetResetRelease(child);
    if (status != OS_EOK) {
        ERROR("Rp1ChildResourcesDestroy: device %u PHY reset line could not be restored (%u)",
              child->DeviceId, status);
        return status;
    }

    DmConsumerPlanFree(&child->Consumer);
    status = DmIoDestroy(child->Resources.Published.Registers, DEVICE_MAX_REGISTERS);
    if (status != OS_EOK) {
        ERROR("Rp1ChildResourcesDestroy: device %u could not destroy registered resources (%u)",
              child->DeviceId, status);
        return status;
    }
    return OS_EOK;
}
