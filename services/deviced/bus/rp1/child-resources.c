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
 * The requests of an RP1 child device (Rp1ChildResourceControl). Its
 * register resources and firmware node description are answered here.
 * Every request that reaches its dependencies goes to DmConsumerRequest
 * (dependency/consumer/requests.c), as on the platform bus: its stage,
 * clocks, supplies and reset, its GPIO lines, and the controller requests of
 * the clock block and the GPIO block. This file adds the rules of the RP1
 * bus to those requests (__Rp1RequestRules). Rp1ChildResourcesDestroy releases the registered
 * resources once every user of the child has stopped. Rp1ChildPreparationEnd
 * releases what a driver prepared once the process of that driver ended.
 *
 * Every child has a dependency plan, decoded from its own node: its clocks,
 * supplies, pin states and GPIO lines. The rp1 driver switches the clocks
 * and pin states, once it has enabled the clock block as a clock controller
 * and the GPIO block as a GPIO and pin controller
 * (dependency/controller/clock-owner.c and pins-owner.c forward to it). The
 * MAC's driver sets the reset line of its PHY itself, with the GPIO line
 * request, which goes to the same driver. A child whose plan is empty keeps
 * what the firmware set up, so its preparation acquires nothing and only
 * records which process prepared it.
 */

#include <bus/rp1/bus.h>
#include <bus/rp1/child.h>
#include <bus/rp1/registers.h>
#include <bus/rp1/runtime.h>
#include <bus/rp1/waiting.h>
#include <bus/pci/device.h>
#include <core/io.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>
#include <firmware/tree/node.h>
#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <string.h>

// The kinds of controller an RP1 child may work as: the clock block is a
// clock controller, and the GPIO block a GPIO and pin controller. The
// firmware kind and the I2C kind are refused. No RP1 block talks to the
// platform firmware, and deviced uses no I2C controller of RP1.
#define RP1_CONTROLLER_KINDS (DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS)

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

    // The answer goes back in the same buffer. Clear what the driver sent,
    // so bytes past the copied window are zero. FdtNodeDescriptionRead
    // refuses a depth above DEVICE_FIRMWARE_NODE_MAX_DEPTH.
    memset(&request->Data[0], 0, sizeof(request->Data));
    status = FdtNodeDescriptionRead(
        child->Bus->Host->Tree,
        child->Firmware.NodeOffset,
        request->Depth,
        request->Offset,
        &request->Data[0],
        sizeof(request->Data),
        &request->Length,
        &request->Count
    );
    if (status != OS_EOK) {
        ERROR("__Rp1FirmwareNodeRequest: device %u node %u description at depth %u and offset %u could not be "
              "read (%u)", child->DeviceId, child->Firmware.NodeOffset, request->Depth, request->Offset, status);
    }
    return status;
}

// Tells whether the plan of a child holds an entry that an owner serves,
// such as a clock of the clock block or a pin state of the GPIO block. A plan
// that is empty, or holds only fixed entries such as the crystal of the clock
// block, makes a preparation that holds nothing.
static int
__Rp1ChildHasOwnedEntries(
    _In_ const struct Rp1Child* child)
{
    for (uint32_t i = 0; i < child->Consumer.PlanCount; i++) {
        if (!child->Consumer.Plan[i].Fixed) {
            return 1;
        }
    }
    return 0;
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
    child->Consumer.BusName = "RP1";
    child->Consumer.PlanScope = DmConsumerPlanOwnNode;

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
    return __Rp1ChildHasOwnedEntries(child) && child->Consumer.Preparation != NULL;
}

int
Rp1ChildControllerInUse(
    _In_ const struct Rp1Child* child)
{
    int inUse;

    DmDependencyLock();
    inUse = DmControllerInUse(&child->Consumer);
    DmDependencyUnlock();
    return inUse;
}

oserr_t
Rp1ChildRequirePrepared(
    _In_ const struct Rp1Child* child,
    _In_ uuid_t                 principal)
{
    // A child whose plan has no entry that an owner serves holds nothing that
    // a DMA or interrupt reference could keep in use, so it needs no
    // preparation for them.
    if (!__Rp1ChildHasOwnedEntries(child)) {
        return OS_EOK;
    }

    // A bus that is shutting down, or a device that is not prepared yet, is a
    // normal answer. The driver prepares first.
    if (Rp1BusIsShuttingDown(child->Bus)) {
        TRACE("Rp1ChildRequirePrepared: device %u bus is shutting down", child->DeviceId);
        return OS_EBUSY;
    }

    if (!Rp1BusIsSetUp(child->Bus) || !DmConsumerIsPrepared(&child->Consumer)) {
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
// a clock. A child whose plan names no owned entry has nothing to take away.
// Runs from the child's request, without the dependency lock. The DMA
// references and the sources of the runtime are kept under the bus lock, so
// the check takes it.
static oserr_t
__StageCheckIdle(
    _In_ void*            context,
    _In_ enum DeviceStage stage)
{
    struct Rp1Child* child = context;
    oserr_t          status = OS_EOK;

    if (!__Rp1ChildHasOwnedEntries(child)) {
        return OS_EOK;
    }

    usched_mtx_lock(&child->Bus->Lock);
    if (__Rp1ChildInUse(child)) {
        WARNING("__StageCheckIdle: device %u stage %u still holds %u DMA references or an interrupt source (%u)",
                child->DeviceId, stage, child->Resources.DmaReferences, OS_EBUSY);
        status = OS_EBUSY;
    }
    usched_mtx_unlock(&child->Bus->Lock);
    return status;
}

// The CheckPrepare entry of the RP1 bus. A child is prepared on C0 only, the
// chip the rp1 driver serves. The chip ID is read when the
// runtime starts, which happens before any child is prepared. The clocks a
// child names are checked by the plan decoder (their "#clock-cells") and by
// the rp1 driver, which refuses a clock it does not serve.
static oserr_t
__StageCheckPrepare(
    _In_ void* context)
{
    struct Rp1Child* child = context;

    if (child->Bus->ChipId != RP1_CHIP_ID_C0) {
        WARNING("__StageCheckPrepare: device %u RP1 chip ID 0x%x is not supported, 0x%x (C0) is",
                child->DeviceId, child->Bus->ChipId, RP1_CHIP_ID_C0);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// The IsShuttingDown entry of the RP1 bus, see struct DmConsumerRequestRules.
// Called from a child's request without the bus lock. The state of the bus
// does not change while one of its children is busy: Rp1RuntimePrepareRemoval
// and Rp1RuntimeStop refuse then, and a runtime start begins with a stop.
static int
__Rp1RulesIsShuttingDown(
    _In_ void* bus)
{
    return Rp1BusIsShuttingDown(bus);
}

// Fills in what the RP1 bus adds to the dependency requests of a child: its
// stage checks, the kinds of controller a child may work as, the refusals
// while the bus shuts down, and the release of its waiting children.
static void
__Rp1RequestRules(
    _In_  struct Rp1Child*               child,
    _Out_ struct DmConsumerRequestRules* rules)
{
    rules->Stage.CheckIdle = __StageCheckIdle;
    rules->Stage.CheckPrepare = __StageCheckPrepare;
    rules->Stage.Context = child;
    rules->ControllerKinds = RP1_CONTROLLER_KINDS;
    rules->IsShuttingDown = __Rp1RulesIsShuttingDown;

    // Takes the bus lock and the dependency lock itself, and skips a bus
    // that is shutting down.
    rules->ReleaseWaiting = Rp1WaitingReleaseCallback;
    rules->Bus = child->Bus;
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

// Answers the requests that read the child's description here, and passes
// every other request on to DmConsumerRequest with the rules of this bus.
// Call with the child busy and without the bus lock.
oserr_t
Rp1ChildResourceControl(
    _InOut_ struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    struct DmConsumerRequestRules rules;

    // The request gate refused the request already if the bus is not set up
    // (__Rp1CheckBus in child.c). DmConsumerRequest refuses the requests that
    // set something up once the bus is shutting down.
    switch (request) {
        case OSIOCTLREQUEST_FIRMWARE_NODE:
            return __Rp1FirmwareNodeRequest(child, buffer, length);

        case OSIOCTLREQUEST_DEVICE_RESOURCES:
            return __Rp1ChildResourcesRequest(child, buffer, length);

        default:
            break;
    }

    // DmConsumerRequest logs its own failures, and answers OS_ENOTSUPPORTED
    // for a request it does not know.
    __Rp1RequestRules(child, &rules);
    return DmConsumerRequest(&child->Consumer, child->DeviceId, principal, request, buffer, length, &rules);
}

void
Rp1ChildPreparationEnd(
    _InOut_ struct Rp1Child* child)
{
    uint32_t references;
    int      inUse;
    oserr_t  status;

    // The driver's supply choices end with the driver.
    DmConsumerSupplyChoicesClear(&child->Consumer);

    if (child->Consumer.Preparation != NULL) {
        // DMA and interrupt users keep the clocks in use, so a child that
        // still has them keeps its dependencies. A child whose plan names no
        // owned entry has nothing to take away. The DMA references and the
        // sources are kept under the bus lock.
        usched_mtx_lock(&child->Bus->Lock);
        inUse = __Rp1ChildHasOwnedEntries(child) && __Rp1ChildInUse(child);
        references = child->Resources.DmaReferences;
        usched_mtx_unlock(&child->Bus->Lock);
        if (inUse) {
            ERROR("Rp1ChildPreparationEnd: device %u keeps its dependencies, it still holds %u DMA references "
                  "or an interrupt source", child->DeviceId, references);
            return;
        }

        // The releases may send requests to the rp1 driver, so no lock is
        // held for them.
        status = DmConsumerRelease(&child->Consumer);
        if (status != OS_EOK) {
            ERROR("Rp1ChildPreparationEnd: device %u dependencies could not be released (%u)",
                  child->DeviceId, status);
            return;
        }
    }
}

oserr_t
Rp1ChildResourcesDestroy(
    _InOut_ struct Rp1Child* child)
{
    oserr_t status;

    // The bus is destroyed only after the registry removed every child, and
    // a request marks its child idle before it returns. A busy child here is
    // a broken caller. Keep the child, so nothing a request uses is freed.
    if (DmConsumerIsBusy(&child->Consumer)) {
        ERROR("Rp1ChildResourcesDestroy: device %u has a request running", child->DeviceId);
        return OS_EBUSY;
    }

    // Before destroying the child's public handles, give back the clocks, pin
    // states and GPIO lines of a driver that never called DeviceStop. A
    // child that still has DMA or interrupt users keeps them, and so does one
    // whose release fails. Keep the child then, so that the call can be
    // repeated.
    if (child->Consumer.Preparation != NULL) {
        if (__Rp1ChildHasOwnedEntries(child) && __Rp1ChildInUse(child)) {
            WARNING("Rp1ChildResourcesDestroy: device %u still holds %u DMA references or an interrupt source",
                    child->DeviceId, child->Resources.DmaReferences);
            return OS_EBUSY;
        }

        // The releases may send requests to the rp1 driver, so no lock is
        // held for them. No request of the child runs any more.
        status = DmConsumerRelease(&child->Consumer);
        if (status != OS_EOK) {
            ERROR("Rp1ChildResourcesDestroy: device %u dependencies could not be released (%u)",
                  child->DeviceId, status);
            return status;
        }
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
