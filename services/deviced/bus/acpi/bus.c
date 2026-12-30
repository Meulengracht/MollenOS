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
 * The ACPI device bus, stages B1 to B3 of docs/acpi-device-bus-design.md:
 * the publication of the namespace devices, their resources, and the binding
 * of drivers to them.
 *
 * The walk itself runs on the AML thread (firmware/acpi/devices.c) and hands
 * back a list, with the resources of _CRS kept for each published device.
 * This file never calls ACPICA. It publishes from the list. Each published
 * device gets the bus operations of device.c, which answer its resource and
 * interrupt requests from the kept resources.
 *
 * After publication the bus works out the DMA route of each published
 * device (dma.c) and then enables binding. A device that has to wait for its
 * controllers is published without binding, and connections.c binds it once
 * they are there.
 *
 * The log lines about the devices, their resources, their DMA routes and
 * their waits are in bus-log.c, with the order they are printed in.
 */

#include <bus/acpi/bus.h>
#include <bus/acpi/bus-log.h>
#include <bus/acpi/device.h>
#include <core/publication.h>
#include <ddk/firmware/firmware.h>
#include <os/syslog.h>
#include <firmware/acpi/devices.h>
#include <stdlib.h>
#include <string.h>

// Where the bus is in its startup step. BindingPending: every device is
// published, but the registration of their DMA routes or the binding of
// drivers failed in a way that may pass on the next startup attempt.
// Published: every device is published and binding is enabled for every
// device that may get a driver.
enum __AcpiBusState {
    __AcpiBusNotStarted,
    __AcpiBusBindingPending,
    __AcpiBusPublished,
    __AcpiBusAbsent,
    __AcpiBusFailed
};

/**
 * The bus. Nodes is the list of the walk, with the resources of each
 * device. DeviceIds holds one entry per node: its device ID, or UUID_INVALID
 * when it is not published. Devices holds one entry per node, the context
 * of the bus operations of a published device. The publication group and
 * the device manager keep pointers into both arrays, so they live as long
 * as deviced.
 */
static struct {
    enum __AcpiBusState       State;
    oserr_t                   Failure;
    struct AcpiNodeList       Nodes;
    uuid_t*                   DeviceIds;
    struct AcpiBusDevice*     Devices;
    uuid_t                    RootId;
    struct DmPublicationGroup Publication;
} g_acpiBus = { .State = __AcpiBusNotStarted, .RootId = UUID_INVALID };

uint32_t
AcpiBusPublishedParent(
    _In_ uint32_t index)
{
    uint32_t parent = g_acpiBus.Nodes.Nodes[index].Parent;

    while (parent != ACPI_NODE_NONE) {
        if (g_acpiBus.DeviceIds[parent] != UUID_INVALID) {
            return parent;
        }
        parent = g_acpiBus.Nodes.Nodes[parent].Parent;
    }
    return ACPI_NODE_NONE;
}

/******************************************************************************
 * Publication.
 *****************************************************************************/

static oserr_t
__PublishRoot(void)
{
    DmDeviceRegistration_t registration = { .Kind = DmDeviceDescriptionGeneric };
    Device_t               root = { .Kind = DeviceDescriptionBase, .Length = sizeof(Device_t), .ParentId = UUID_INVALID };
    oserr_t                status;

    registration.Description = &root;
    status = DmPublicationAddCopy(&g_acpiBus.Publication, &registration, "ACPI namespace", 0,
                                  &g_acpiBus.RootId);
    if (status != OS_EOK) {
        ERROR("acpi: the root device of the bus could not be published (%u)", status);
        return status;
    }
    return OS_EOK;
}

// The device ID a node is published under: the nearest device above it that
// was published, or the bus root.
static uuid_t
__ParentDeviceId(
    _In_ uint32_t index)
{
    uint32_t parent = AcpiBusPublishedParent(index);

    if (parent == ACPI_NODE_NONE) {
        return g_acpiBus.RootId;
    }
    return g_acpiBus.DeviceIds[parent];
}

// Publishes one node with the bus operations that answer its requests. A
// published node may get a driver once the group enables binding. A
// kernel-managed node never does (D26). A failure is logged, and the node's
// children are published under its parent instead.
static void
__PublishNode(
    _In_ uint32_t index)
{
    const struct AcpiNode* node = &g_acpiBus.Nodes.Nodes[index];
    DmDeviceRegistration_t registration = { .Kind = DmDeviceDescriptionAcpi };
    AcpiDevice_t           description = node->Description;
    oserr_t                status;

    description.Base.ParentId = __ParentDeviceId(index);
    if (node->Role == AcpiNodeKernelManaged) {
        description.Flags |= ACPI_DEVICE_KERNEL_MANAGED;
    }

    status = AcpiBusDeviceInitialize(&g_acpiBus.Devices[index], node, &g_acpiBus.DeviceIds[index]);
    if (status != OS_EOK) {
        ERROR("acpi: %s could not be published, its requests can't be served (%u)", description.Path, status);
        return;
    }

    registration.Description = &description.Base;
    registration.Bus.Operations = &g_acpiDeviceOperations;
    registration.Bus.Context = &g_acpiBus.Devices[index];
    status = DmPublicationAddCopy(&g_acpiBus.Publication, &registration, description.Path, 0,
                                  &g_acpiBus.DeviceIds[index]);
    if (status != OS_EOK) {
        ERROR("acpi: %s could not be published (%u)", description.Path, status);
        return;
    }
}

// Marks a published node for binding, unless it waits for its controllers,
// in which case connections.c binds it later. A kernel-managed node is never
// marked. Runs once every node is published, as a GpioInt pin that another
// device names too changes whether a device waits.
static void
__AllowNode(
    _In_ uint32_t index)
{
    oserr_t status;

    if (g_acpiBus.Nodes.Nodes[index].Role != AcpiNodePublished || g_acpiBus.DeviceIds[index] == UUID_INVALID) {
        return;
    }

    if (AcpiConnectionsMustWait(&g_acpiBus.Devices[index])) {
        return;
    }

    // The device stays published without a driver when this fails.
    status = DmPublicationAllowBinding(&g_acpiBus.Publication, g_acpiBus.DeviceIds[index]);
    if (status != OS_EOK) {
        ERROR("acpi: %s could not be marked for binding, it gets no driver (%u)",
              g_acpiBus.Nodes.Nodes[index].Description.Path, status);
    }
}

// Publishes the root, then every published and kernel-managed node in walk
// order, so each parent is published before its children.
static oserr_t
__Publish(void)
{
    oserr_t status;

    status = __PublishRoot();
    if (status != OS_EOK) {
        return status;
    }

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        enum AcpiNodeRole role = g_acpiBus.Nodes.Nodes[i].Role;

        if (role == AcpiNodePublished || role == AcpiNodeKernelManaged) {
            __PublishNode(i);
        }
    }

    // A GpioInt pin that two devices name gets no line for either. That is
    // settled before the waits, so such a device does not wait for its route.
    AcpiConnectionsRefuseSharedPins();
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        __AllowNode(i);
    }

    status = DmPublicationFinish(&g_acpiBus.Publication);
    if (status != OS_EOK) {
        ERROR("acpi: the publication of the bus could not be finished (%u)", status);
        return status;
    }
    return OS_EOK;
}

// The number of devices a driver may be bound to now: published, not
// kernel managed and not waiting for a controller. A device whose binding
// mark failed has its own error line.
static uint32_t
__CountBindable(void)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        if (g_acpiBus.Nodes.Nodes[i].Role == AcpiNodePublished && g_acpiBus.DeviceIds[i] != UUID_INVALID &&
            g_acpiBus.Devices[i].Consumer.Binding != DmConsumerBindingWaiting) {
            count++;
        }
    }
    return count;
}

static void
__Fail(
    _In_  oserr_t                 status,
    _Out_ struct DmStartupResult* result)
{
    g_acpiBus.State = __AcpiBusFailed;
    g_acpiBus.Failure = status;
    result->Status = status;
    result->Outcome = DmStartupFailed;
}

/******************************************************************************
 * DMA routes (stage B3).
 *****************************************************************************/

// Works out the DMA route of every published or kernel-managed device and
// stores it in the device's context. Runs before binding, so no request reads
// the context while it is written.
static void
__ResolveDma(void)
{
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        if (g_acpiBus.DeviceIds[i] == UUID_INVALID) {
            continue;
        }
        AcpiBusDmaResolve(&g_acpiBus.Nodes.Nodes[i], &g_acpiBus.Devices[i].Dma);
    }
}

// Registers the DMA route of every published device, then lets drivers bind.
// Drivers may ask for their resources and DMA as soon as they start, so both
// wait until every device is published. The publication group keeps what
// worked, so a later startup attempt goes on where this one stopped.
static oserr_t
__EnableBinding(void)
{
    oserr_t status;

    status = DmPublicationPrepareDma(&g_acpiBus.Publication);
    if (status != OS_EOK) {
        ERROR("acpi: the DMA routes of the bus could not be registered (%u)", status);
        return status;
    }

    status = DmPublicationEnableBinding(&g_acpiBus.Publication);
    if (status != OS_EOK) {
        ERROR("acpi: drivers could not be bound to the devices of the bus (%u)", status);
        return status;
    }
    return OS_EOK;
}

// Tells whether a published device is held back for a controller.
static int
__HasWaitingDevice(void)
{
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        if (g_acpiBus.DeviceIds[i] != UUID_INVALID &&
            g_acpiBus.Devices[i].Consumer.Binding == DmConsumerBindingWaiting) {
            return 1;
        }
    }
    return 0;
}

// The step's answer after __EnableBinding. A failure that may pass later
// keeps the bus in BindingPending for the next attempt.
static void
__FinishBinding(
    _In_  oserr_t                 status,
    _Out_ struct DmStartupResult* result)
{
    __DmStartupFromStatus(status, result);
    switch (result->Outcome) {
        case DmStartupComplete:
            g_acpiBus.State = __AcpiBusPublished;
            DEBUG("acpi: binding enabled for %u devices, kernel-managed devices are never bound",
                  __CountBindable());

            // The driver of a PCI function may have enabled a controller since the
            // waits were decided. No device was released for it yet.
            if (__HasWaitingDevice()) {
                AcpiConnectionsReleaseWaiting("a controller");
            }
            break;
        case DmStartupRetry:
            g_acpiBus.State = __AcpiBusBindingPending;
            break;
        default:
            __Fail(status, result);
            break;
    }
}

void
AcpiBusEnumerate(
    _Out_ struct DmStartupResult* result)
{
    OSFirmwareInfo_t info;
    oserr_t          status;

    switch (g_acpiBus.State) {
        case __AcpiBusPublished:
        case __AcpiBusAbsent:
            __DmStartupFromStatus(OS_EOK, result);
            return;
        case __AcpiBusBindingPending:
            __FinishBinding(__EnableBinding(), result);
            return;
        case __AcpiBusFailed:
            result->Status = g_acpiBus.Failure;
            result->Outcome = DmStartupFailed;
            return;
        case __AcpiBusNotStarted:
            break;
    }

    status = FirmwareQuery(&info);
    if (status != OS_EOK) {
        ERROR("AcpiBusEnumerate: FirmwareQuery failed: %u", status);
        __DmStartupFromStatus(status, result);
        return;
    }

    // The bus only describes a machine whose firmware is ACPI first.
    if (info.Primary != OSFIRMWARE_ACPI) {
        DEBUG("acpi: ACPI is not the primary firmware, no ACPI device bus");
        g_acpiBus.State = __AcpiBusAbsent;
        __DmStartupFromStatus(OS_EOK, result);
        return;
    }

    status = AcpiNamespaceListDevices(&g_acpiBus.Nodes);
    if (status == OS_ENOENT) {
        g_acpiBus.State = __AcpiBusAbsent;
        __DmStartupFromStatus(OS_EOK, result);
        return;
    }
    if (status != OS_EOK) {
        ERROR("AcpiBusEnumerate: the namespace devices could not be listed (%u)", status);
        AcpiNodeListDestroy(&g_acpiBus.Nodes);
        __Fail(status, result);
        return;
    }

    if (g_acpiBus.Nodes.Count != 0) {
        g_acpiBus.DeviceIds = malloc(g_acpiBus.Nodes.Count * sizeof(uuid_t));
        g_acpiBus.Devices = calloc(g_acpiBus.Nodes.Count, sizeof(struct AcpiBusDevice));
        if (g_acpiBus.DeviceIds == NULL || g_acpiBus.Devices == NULL) {
            ERROR("AcpiBusEnumerate: no memory for the records of %u devices", g_acpiBus.Nodes.Count);
            free(g_acpiBus.DeviceIds);
            free(g_acpiBus.Devices);
            g_acpiBus.DeviceIds = NULL;
            g_acpiBus.Devices = NULL;
            AcpiNodeListDestroy(&g_acpiBus.Nodes);
            __Fail(OS_EOOM, result);
            return;
        }
        for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
            g_acpiBus.DeviceIds[i] = UUID_INVALID;
        }
    }

    // A failed publication keeps the list and the devices that are already
    // published, as the publication group points into DeviceIds.
    status = __Publish();
    AcpiBusLogDevices(&g_acpiBus.Nodes);
    if (status != OS_EOK) {
        __Fail(status, result);
        return;
    }

    __ResolveDma();
    AcpiBusLogDma(&g_acpiBus.Nodes);
    AcpiBusLogWaiting(&g_acpiBus.Nodes);
    __FinishBinding(__EnableBinding(), result);
}

enum AcpiBusIdAnswer
AcpiBusListsId(
    _In_ const char* const* ids,
    _In_ uint32_t           count)
{
    if (g_acpiBus.State == __AcpiBusNotStarted) {
        return AcpiBusIdNotKnownYet;
    }

    // A failed bus may still hold the list of the walk, and a device it
    // lists is described by firmware even when it could not be published.
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiNode* node = &g_acpiBus.Nodes.Nodes[i];

        if (node->Role != AcpiNodePublished) {
            continue;
        }
        for (uint32_t j = 0; j < count; j++) {
            if (AcpiDeviceHasId(&node->Description, ids[j])) {
                return AcpiBusIdListed;
            }
        }
    }
    return AcpiBusIdNotListed;
}

int
AcpiBusBindingIsEnabled(void)
{
    return g_acpiBus.State == __AcpiBusPublished;
}

uint32_t
AcpiBusDeviceCount(void)
{
    // The arrays exist once the walk has listed the devices.
    return g_acpiBus.DeviceIds != NULL ? g_acpiBus.Nodes.Count : 0;
}

struct AcpiBusDevice*
AcpiBusDeviceAt(
    _In_ uint32_t index)
{
    if (index >= AcpiBusDeviceCount() || g_acpiBus.DeviceIds[index] == UUID_INVALID) {
        return NULL;
    }
    return &g_acpiBus.Devices[index];
}

const struct AcpiNode*
AcpiBusFindNode(
    _In_ const char* path)
{
    for (uint32_t i = 0; i < AcpiBusDeviceCount(); i++) {
        if (g_acpiBus.DeviceIds[i] != UUID_INVALID && !strcmp(g_acpiBus.Nodes.Nodes[i].Description.Path, path)) {
            return &g_acpiBus.Nodes.Nodes[i];
        }
    }
    return NULL;
}
