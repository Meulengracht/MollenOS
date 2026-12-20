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
 * register resources, firmware node description and Ethernet configuration
 * are answered here. Every request that reaches its dependencies goes to
 * DmConsumerRequest (dependency/consumer/requests.c), as on the platform
 * bus: its stage, clocks, supplies and reset, the reset of the PHY of the
 * Ethernet MAC, and the controller requests of the clock block and the GPIO
 * block. This file adds the rules of the RP1 bus to those requests
 * (__Rp1RequestRules). Rp1ChildResourcesDestroy releases the registered
 * resources once every user of the child has stopped.
 *
 * Only the UARTs and the Ethernet MAC have a dependency plan: their clocks
 * and pin states. The rp1 driver switches both, once it has enabled the
 * clock block as a clock controller and the GPIO block as a GPIO and pin
 * controller (dependency/controller/clock-owner.c and pins-owner.c forward
 * to it). The reset pulse of the Ethernet PHY goes to the same driver as
 * GPIO requests (dependency/consumer/phy-reset.c). Every other child keeps
 * what the firmware set up, so its preparation acquires nothing and only
 * records which process prepared it.
 */

#include <bus/rp1/bus.h>
#include <bus/rp1/child.h>
#include <bus/rp1/registers.h>
#include <bus/rp1/runtime.h>
#include <bus/rp1/serial.h>
#include <bus/rp1/waiting.h>
#include <bus/pci/device.h>
#include <core/io.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>
#include <firmware/bindings/ethernet.h>
#include <firmware/tree/node.h>
#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <fdt/reader.h>
#include <string.h>

// The kinds of controller an RP1 child may work as: the clock block is a
// clock controller, and the GPIO block a GPIO and pin controller. The
// firmware kind and the I2C kind are refused. No RP1 block talks to the
// platform firmware, and deviced uses no I2C controller of RP1.
#define RP1_CONTROLLER_KINDS (DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS)

// The Ethernet MAC names four clocks: pclk, hclk, tsu_clk and tx_clk, in
// that order. pclk and hclk are both clk_sys.
#define RP1_ETHERNET_CLOCK_COUNT 4U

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

// A board name may come before the name of the MAC in the compatible list.
int
Rp1ChildIsEthernet(
    _In_ const struct Rp1Child* child)
{
    return FdtStringListContains(child->Firmware.Compatible, child->Firmware.CompatibleLength, "raspberrypi,rp1-gem");
}

// Tells whether deviced sets up the dependencies of a child: its clocks and
// pin states. That is the case for the UARTs and the Ethernet MAC.
static int
__Rp1ChildHasPlan(
    _In_ const struct Rp1Child* child)
{
    return Rp1ChildIsEthernet(child) || Rp1SerialIsDevice(child);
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
    // stops it.
    if (!Rp1BusIsSetUp(child->Bus) || !DmConsumerIsPrepared(&child->Consumer) ||
        DmPhyResetHasFailed(&child->Consumer)) {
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

// Checks that the MAC names the four clocks of C0, by name, order and ID,
// all from one clock controller. The MAC driver and the clock rate answers
// rely on that layout, and nothing else checks it. The dependency plan also
// holds the MAC's other dependencies, such as the pin state of the PHY
// interrupt line on a Compute Module 5 (eth0_irq_pins), so only the clock
// entries are counted. They keep the order of the "clocks" property.
// Changes nothing.
static oserr_t
__Rp1EthernetCheckClocks(
    _In_ const struct Rp1Child* child)
{
    static const uint32_t               clocks[] = { RP1_CLOCK_ID_SYS, RP1_CLOCK_ID_SYS, RP1_CLOCK_ID_ETH_TSU, RP1_CLOCK_ID_ETH };
    static const char                   names[] = "pclk\0hclk\0tsu_clk\0tx_clk";
    const struct FdtPlatformDependency* found[RP1_ETHERNET_CLOCK_COUNT];
    const struct FdtPlatformDependency* plan = child->Consumer.Plan;
    const struct FdtResources*          node;
    uint32_t                            count = 0;
    uint32_t                            i;

    node = FdtTreeNode(child->Bus->Host->Tree, child->Firmware.NodeOffset);
    if (node == NULL) {
        ERROR("__Rp1EthernetCheckClocks: device %u node %u is not in the device tree",
              child->DeviceId, child->Firmware.NodeOffset);
        return OS_ENOENT;
    }

    for (i = 0; i < child->Consumer.PlanCount; i++) {
        if (plan[i].Kind != FdtPlatformClock) {
            continue;
        }

        if (count == RP1_ETHERNET_CLOCK_COUNT) {
            WARNING("__Rp1EthernetCheckClocks: node %u has more than %u clock references",
                    node->NodeOffset, RP1_ETHERNET_CLOCK_COUNT);
            return OS_ENOTSUPPORTED;
        }
        found[count++] = &plan[i];
    }

    if (count != RP1_ETHERNET_CLOCK_COUNT) {
        WARNING("__Rp1EthernetCheckClocks: node %u has %u clock references, %u are supported",
                node->NodeOffset, count, RP1_ETHERNET_CLOCK_COUNT);
        return OS_ENOTSUPPORTED;
    }

    if (node->ClockNamesLength != sizeof(names) || memcmp(node->ClockNames, names, sizeof(names))) {
        WARNING("__Rp1EthernetCheckClocks: node %u clock names (%u bytes) are not pclk, hclk, tsu_clk, tx_clk",
                node->NodeOffset, node->ClockNamesLength);
        return OS_ENOTSUPPORTED;
    }

    for (i = 0; i < RP1_ETHERNET_CLOCK_COUNT; i++) {
        if (found[i]->ArgumentCount != 1 || found[i]->Arguments[0] != clocks[i]) {
            WARNING("__Rp1EthernetCheckClocks: node %u clock %u has %u arguments (first %u), expected clock ID %u",
                    node->NodeOffset, i, found[i]->ArgumentCount,
                    found[i]->ArgumentCount != 0 ? found[i]->Arguments[0] : 0, clocks[i]);
            return OS_ENOTSUPPORTED;
        }

        if (found[i]->NodeOffset != found[0]->NodeOffset) {
            WARNING("__Rp1EthernetCheckClocks: node %u clock %u comes from node %u, clock 0 from node %u",
                    node->NodeOffset, i, found[i]->NodeOffset, found[0]->NodeOffset);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

// The CheckPrepare entry of the RP1 bus. deviced knows the firmware layout
// of the clocks only for C0, and the firmware description of a UART or MAC
// must have the layout its driver relies on. The chip ID is read when the
// runtime starts, which happens before any child is prepared.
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

    if (Rp1ChildIsEthernet(child)) {
        return __Rp1EthernetCheckClocks(child);
    }
    return Rp1SerialCheckPrepare(child);
}

// The IsShuttingDown entry of the RP1 bus, see struct DmConsumerRequestRules.
// The caller holds the bus lock.
static int
__Rp1RulesIsShuttingDown(
    _In_ void* bus)
{
    return Rp1BusIsShuttingDown(bus);
}

// The ReleaseWaiting entry of the RP1 bus. The caller holds the bus lock and
// the dependency lock.
static void
__Rp1RulesReleaseWaiting(
    _In_ void* bus)
{
    Rp1WaitingRelease(bus);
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
    rules->ReleaseWaiting = __Rp1RulesReleaseWaiting;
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
// Call with the bus lock held. Only the MAC has a PHY, so a PHY reset for
// any other child is refused here.
oserr_t
Rp1ChildResourceControl(
    _InOut_ struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    struct DmConsumerRequestRules rules;

    // Resource and stage requests stay available while removal is prepared,
    // so a driver can still stop its device and release its setup.
    // DmConsumerRequest refuses the requests that set something up once the
    // bus is shutting down.
    if (!Rp1BusIsSetUp(child->Bus)) {
        WARNING("Rp1ChildResourceControl: device %u bus is not ready for request 0x%x",
                child->DeviceId, request);
        return OS_EBUSY;
    }

    switch (request) {
        case OSIOCTLREQUEST_ETHERNET_CONFIG:
            return __Rp1EthernetConfigRequest(child, buffer, length);

        case OSIOCTLREQUEST_FIRMWARE_NODE:
            return __Rp1FirmwareNodeRequest(child, buffer, length);

        case OSIOCTLREQUEST_DEVICE_RESOURCES:
            return __Rp1ChildResourcesRequest(child, buffer, length);

        case OSIOCTLREQUEST_ETHERNET_PHY_RESET:
            if (!Rp1ChildIsEthernet(child)) {
                TRACE("Rp1ChildResourceControl: device %u has no PHY to reset", child->DeviceId);
                return OS_ENOTSUPPORTED;
            }
            break;

        default:
            break;
    }

    // DmConsumerRequest logs its own failures, and answers OS_ENOTSUPPORTED
    // for a request it does not know.
    __Rp1RequestRules(child, &rules);
    return DmConsumerRequest(&child->Consumer, child->DeviceId, principal, request, buffer, length, &rules);
}

oserr_t
Rp1ChildResourcesDestroy(
    _InOut_ struct Rp1Child* child)
{
    oserr_t status;

    // Before destroying the child's public handles, give back the clocks, pin
    // states and PHY reset line of a driver that never called DeviceStop. A
    // child that still has DMA or interrupt users keeps them, and so does one
    // whose release fails. Keep the child then, so that the call can be
    // repeated.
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

    // The line keeps the level of the last pulse. Only the use of its GPIO
    // controller ends.
    DmDependencyLock();
    DmPhyResetRelease(&child->Consumer);
    DmDependencyUnlock();

    DmConsumerPlanFree(&child->Consumer);
    status = DmIoDestroy(child->Resources.Published.Registers, DEVICE_MAX_REGISTERS);
    if (status != OS_EOK) {
        ERROR("Rp1ChildResourcesDestroy: device %u could not destroy registered resources (%u)",
              child->DeviceId, status);
        return status;
    }
    return OS_EOK;
}
