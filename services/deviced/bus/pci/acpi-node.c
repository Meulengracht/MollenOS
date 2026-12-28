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
 *
 * The ACPI node of a PCI function. See acpi-node.h.
 */

//#define __TRACE

#include <bus/pci/acpi-node.h>
#include <bus/pci/acpi-query.h>
#include <bus/pci/device.h>
#include <bus/pci/host-private.h>
#include <bus/pci/interrupts.h>
#include <ddk/devices/acpi-evaluate.h>
#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>
#include <stdlib.h>

#if defined(__OSCONFIG_ACPI_SUPPORT)
#include <bus/acpi/device.h>
#endif

/**
 * Whether the driver of the function has prepared it (DevicePrepare). Only a
 * prepared function may work as a controller, and it stays prepared while it does.
 */
enum __PciAcpiNodeStage {
    __PciAcpiNodeStopped = 0,
    __PciAcpiNodePrepared
};

/**
 * Whether an evaluation for the function's driver runs on the AML thread. One runs
 * at a time per function. A second request is answered OS_EBUSY.
 */
enum __PciAcpiNodeEvaluation {
    __PciAcpiNodeEvaluationIdle = 0,
    __PciAcpiNodeEvaluationRunning
};

/**
 * @brief The ACPI node of one function. Handle and Path come from the namespace
 * query (struct AcpiPciNode) and stay valid as long as deviced runs. Consumer holds
 * the controller record while the function works as a controller. Only its Name and
 * Controller are used, as the function has no dependency plan.
 */
struct PciAcpiNode {
    void*                        Handle;
    const char*                  Path;
    enum __PciAcpiNodeStage      Stage;
    enum __PciAcpiNodeEvaluation Evaluation;
    struct DmDependencyConsumer  Consumer;
};

void
PciAcpiNodeFind(
    _InOut_ PciDevice_t* device)
{
    struct AcpiPciQuery query = { .Type = AcpiPciQueryNode };
    union AcpiPciResult result = { 0 };
    struct PciAcpiNode* node;
    oserr_t             status;

    if (device->AcpiNode != NULL || device->Host->AcpiRootId == 0 || !PciDeviceAllowsDriverBinding(device)) {
        return;
    }

    // Logs its own failure.
    status = PciAcpiQuerySetFunction(device, &query);
    if (status != OS_EOK) {
        return;
    }

    // Most functions have no node, so OS_ENOENT is a normal answer.
    status = PciAcpiQuery(&query, &result);
    if (status == OS_ENOENT) {
        return;
    }
    if (status != OS_EOK) {
        WARNING("PciAcpiNodeFind: %u:%u:%u.%u works without its ACPI node, the lookup failed (%u)",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);
        return;
    }

    node = calloc(1, sizeof(struct PciAcpiNode));
    if (node == NULL) {
        ERROR("PciAcpiNodeFind: no memory for the ACPI node of %u:%u:%u.%u, the function works without it",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
        return;
    }

    node->Handle = result.Node.Handle;
    node->Path = result.Node.Path;
    node->Consumer.Name = result.Node.Path;
    device->AcpiNode = node;
    NOTICE("PCI: %u:%u:%u.%u has the ACPI node %s", device->Host->Identification.Segment,
        device->Bus, device->Slot, device->Function, node->Path);
}

oserr_t
PciAcpiNodePowerOn(
    _In_ const PciDevice_t* device)
{
    if (device->AcpiNode == NULL) {
        return OS_ENOENT;
    }
    return PciAcpiPowerOn(device->AcpiNode->Handle, device->AcpiNode->Path);
}

void
PciAcpiNodePrepare(
    _InOut_ PciDevice_t* device)
{
    if (device->AcpiNode == NULL) {
        return;
    }

    DmDependencyLock();
    device->AcpiNode->Stage = __PciAcpiNodePrepared;
    DmDependencyUnlock();
}

oserr_t
PciAcpiNodeStop(
    _InOut_ PciDevice_t* device)
{
    struct PciAcpiNode* node = device->AcpiNode;

    if (node == NULL) {
        return OS_EOK;
    }

    // Both sides are under one lock, so an enable that runs at the same time either
    // comes first and is seen here, or finds the function stopped.
    DmDependencyLock();
    if (node->Consumer.Controller != NULL) {
        DmDependencyUnlock();
        WARNING("PciAcpiNodeStop: %u:%u:%u.%u still works as the controller %s, it can't be stopped (%u)",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            node->Path, OS_EBUSY);
        return OS_EBUSY;
    }
    node->Stage = __PciAcpiNodeStopped;
    DmDependencyUnlock();
    return OS_EOK;
}

// Has the ACPI device bus bind the devices that waited for the controller. A build
// without ACPI has no such bus, and no function with a node either.
static void
__ReleaseWaiting(
    _In_ const struct PciAcpiNode* node)
{
#if defined(__OSCONFIG_ACPI_SUPPORT)
    AcpiConnectionsReleaseWaiting(node->Path);
#else
    (void)node;
#endif
}

oserr_t
PciAcpiNodeController(
    _InOut_ PciDevice_t*        device,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _In_    void*               buffer,
    _In_    size_t              length)
{
    struct PciAcpiNode*                   node = device->AcpiNode;
    const struct DeviceControllerRequest* body = buffer;
    oserr_t                               status;

    if (node == NULL) {
        WARNING("PciAcpiNodeController: %u:%u:%u.%u has no ACPI node, it can't work as a controller (%u)",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    // DmControllerControlAcpi refuses a bad buffer and the kinds that no ACPI
    // device can have.
    if (buffer != NULL && length == sizeof(struct DeviceControllerRequest) &&
        (body->Kinds & DEVICE_CONTROLLER_GPIO) != 0) {
        WARNING("PciAcpiNodeController: %s is the node of a PCI function, which can't work as a GPIO controller (%u)",
            node->Path, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    DmDependencyLock();
    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE && node->Stage == __PciAcpiNodeStopped) {
        DmDependencyUnlock();
        WARNING("PciAcpiNodeController: %s must be prepared before it works as a controller (%u)",
            node->Path, OS_EBUSY);
        return OS_EBUSY;
    }

    // Logs its own failure.
    status = DmControllerControlAcpi(&node->Consumer, node->Path, device->DeviceId, principal,
        request, buffer, length);
    DmControllerCollect();
    DmDependencyUnlock();
    if (status != OS_EOK) {
        return status;
    }

    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE) {
        // At debug level, as the screen shows it. It is the only line there that names the node
        // of a function.
        DEBUG("PCI %u:%u:%u.%u works as the controller %s", device->Host->Identification.Segment,
            device->Bus, device->Slot, device->Function, node->Path);
        __ReleaseWaiting(node);
    }
    return OS_EOK;
}

// Marks an evaluation as running. Returns OS_EBUSY when one runs already.
static oserr_t
__BeginEvaluation(
    _InOut_ struct PciAcpiNode* node)
{
    oserr_t status = OS_EBUSY;

    PciCriticalSectionEnter();
    if (node->Evaluation == __PciAcpiNodeEvaluationIdle) {
        node->Evaluation = __PciAcpiNodeEvaluationRunning;
        status = OS_EOK;
    }
    PciCriticalSectionLeave();
    return status;
}

static void
__EndEvaluation(
    _InOut_ struct PciAcpiNode* node)
{
    PciCriticalSectionEnter();
    node->Evaluation = __PciAcpiNodeEvaluationIdle;
    PciCriticalSectionLeave();
}

oserr_t
PciAcpiNodeEvaluate(
    _InOut_ PciDevice_t* device,
    _InOut_ void*        buffer,
    _In_    size_t       length)
{
    struct PciAcpiNode* node = device->AcpiNode;
    oserr_t             status;

    if (node == NULL) {
        WARNING("PciAcpiNodeEvaluate: %u:%u:%u.%u has no ACPI node to evaluate (%u)",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    if (buffer == NULL || length != sizeof(struct DeviceAcpiEvaluateRequest)) {
        WARNING("PciAcpiNodeEvaluate: %s got an evaluation buffer %p of length %llu",
            node->Path, buffer, (unsigned long long)length);
        return OS_EINVALPARAMS;
    }

    status = __BeginEvaluation(node);
    if (status != OS_EOK) {
        WARNING("PciAcpiNodeEvaluate: %s already runs an evaluation for its driver (%u)", node->Path, status);
        return status;
    }

    // The check and the AML thread log their own failures. The wait can last until
    // the deadline of an evaluation, so no lock is held.
    status = PciAcpiEvaluate(node->Handle, node->Path, buffer);
    __EndEvaluation(node);
    return status;
}

void
PciAcpiNodeDriverLost(
    _InOut_ PciDevice_t* device)
{
    struct PciAcpiNode* node = device->AcpiNode;

    if (node == NULL) {
        return;
    }

    DmDependencyLock();
    DmControllerEnd(&node->Consumer);
    node->Stage = __PciAcpiNodeStopped;
    DmDependencyUnlock();
}

oserr_t
PciAcpiNodeRemove(
    _InOut_ PciDevice_t* device)
{
    struct PciAcpiNode* node = device->AcpiNode;
    int                 inUse;

    if (node == NULL) {
        return OS_EOK;
    }

    // The record points back to the node, so the node stays until the record is freed.
    DmDependencyLock();
    DmControllerEnd(&node->Consumer);
    inUse = node->Consumer.Controller != NULL;
    DmDependencyUnlock();
    if (inUse) {
        WARNING("PciAcpiNodeRemove: the controller record of %s is still in use (%u)", node->Path, OS_EBUSY);
        return OS_EBUSY;
    }

    device->AcpiNode = NULL;
    free(node);
    return OS_EOK;
}
