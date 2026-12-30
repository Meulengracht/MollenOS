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
 * bcm-display interrupts: the Pixel Valve frame interrupt and the two hot plug
 * lines of HDMI0, each with its fast handler and its registration
 * (docs/display-hotplug-design.md, 4.1).
 */

#include <ddk/devices/firmware_node.h>
#include <os/syslog.h>

#include "device.h"

DDK_IRQ_HANDLER
irqstatus_t
BcmDisplayPvFastInterrupt(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    InterruptResourceTable_t*         resources = context;
    struct BcmDisplayInterruptShared* shared;
    DeviceIo_t*                       pv;
    uint32_t                          status;
    oserr_t                           writeStatus;
    oserr_t                           signalStatus;
    unsigned int                      failures = 0;

    // Runs in kernel interrupt context. Access only the registered resource
    // table and function table: no globals, no library calls and no strings.
    // AArch64 builds pass -mno-outline-atomics so atomic updates stay inline.
    pv = INTERRUPT_IOSPACE(resources, BCM_DISPLAY_IRQ_IO_PV);
    shared = (struct BcmDisplayInterruptShared*)INTERRUPT_RESOURCE(
        resources,
        BCM_DISPLAY_IRQ_MEM_SHARED
    );

    status = (uint32_t)table->ReadIoSpace(pv, BCM_DISPLAY_PV_INTSTAT_OFFSET, sizeof(uint32_t));
    if ((status & BCM_DISPLAY_PV_INT_VFP_START) == 0) {
        return IRQSTATUS_NOT_HANDLED;
    }

    writeStatus = table->WriteIoSpace(
        pv,
        BCM_DISPLAY_PV_INTSTAT_OFFSET,
        BCM_DISPLAY_PV_INT_VFP_START,
        sizeof(uint32_t)
    );
    if (writeStatus != OS_EOK) {
        failures++;
    }

    atomic_fetch_add(&shared->FrameCount, 1U);
    signalStatus = table->EventSignal(resources->HandleResource);
    if (signalStatus != OS_EOK && signalStatus != OS_EINCOMPLETE) {
        failures++;
    }

    if (failures != 0) {
        atomic_fetch_add(&shared->Failures, failures);
    }
    return IRQSTATUS_HANDLED;
}

oserr_t
BcmDisplayInterruptRegister(
    _In_ struct BcmDisplayDevice* device)
{
    DeviceInterrupt_t* interrupt = &device->FrameInterrupt;
    Device_t*          pvDevice = &device->Nodes[BcmDisplayNodePixelValve]->Base;
    uuid_t             pvId = pvDevice->Id;
    uint32_t           count = 0;
    oserr_t            status;
    oserr_t            undoStatus;

    atomic_init(&device->InterruptShared.FrameCount, 0U);
    atomic_init(&device->InterruptShared.Failures, 0U);
    DeviceInterruptInitialize(interrupt, pvDevice);

    status = DeviceInterruptSelectSource(interrupt, 0U);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: selecting PV interrupt line failed: %u", pvId, status);
        return status;
    }
    status = DeviceInterruptAllocate(interrupt, 1U, 1U, &count);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: allocating PV interrupt line failed: %u", pvId, status);
        return status;
    }
    status = DeviceInterruptSetDescriptor(interrupt, 0U, device->EventDescriptor);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: setting PV interrupt event failed: %u", pvId, status);
        goto fail;
    }
    status = DeviceInterruptSetHandler(interrupt, 0U, BcmDisplayPvFastInterrupt);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: setting PV interrupt handler failed: %u", pvId, status);
        goto fail;
    }
    status = DeviceInterruptAddIoResource(interrupt, 0U, &device->Io.PixelValve);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: adding PV register window to interrupt failed: %u", pvId, status);
        goto fail;
    }
    status = DeviceInterruptAddMemoryResource(
        interrupt,
        0U,
        (uintptr_t)&device->InterruptShared,
        sizeof(device->InterruptShared),
        0U
    );
    if (status != OS_EOK) {
        ERROR("bcm-display %u: adding shared interrupt memory failed: %u", pvId, status);
        goto fail;
    }
    return OS_EOK;

fail:
    undoStatus = DeviceInterruptDestroy(interrupt);
    if (undoStatus != OS_EOK) {
        ERROR("bcm-display %u: destroying PV interrupt after failure failed: %u", pvId, undoStatus);
    }
    return status;
}

oserr_t
BcmDisplayInterruptEnable(
    _In_ struct BcmDisplayDevice* device)
{
    oserr_t status;

    status = DeviceInterruptEnable(&device->FrameInterrupt);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: enabling PV interrupt line failed: %u",
              device->Nodes[BcmDisplayNodePixelValve]->Base.Id, status);
    }
    return status;
}

oserr_t
BcmDisplayInterruptDestroy(
    _In_ struct BcmDisplayDevice* device)
{
    oserr_t status;

    status = DeviceInterruptDestroy(&device->FrameInterrupt);
    if (status != OS_EOK) {
        ERROR("bcm-display: destroying PV interrupt line failed: %u", status);
    }
    return status;
}

uint32_t
BcmDisplayInterruptTake(
    _In_ struct BcmDisplayDevice* device)
{
    uint32_t     frames;
    unsigned int failures;

    frames = atomic_exchange(&device->InterruptShared.FrameCount, 0U);
    failures = atomic_exchange(&device->InterruptShared.Failures, 0U);
    if (failures != 0) {
        ERROR("bcm-display: PV fast handler reported %u write or signal failures", failures);
    }
    return frames;
}

/////////////////////////////////////////////////////////////////////////////
// The hot plug lines.

// The names of the lines in "interrupt-names" of the HDMI0 node.
static const char* const g_hotplugLineNames[BcmDisplayHotplugLineCount] = {
    [BcmDisplayHotplugLineConnected] = "hpd-connected",
    [BcmDisplayHotplugLineRemoved] = "hpd-removed"
};

DDK_IRQ_HANDLER
irqstatus_t
BcmDisplayHotplugFastInterrupt(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    InterruptResourceTable_t*       resources = context;
    struct BcmDisplayHotplugShared* shared;
    oserr_t                         status;

    // Runs in kernel interrupt context, with the limits of
    // BcmDisplayPvFastInterrupt. The kernel has cleared the line at its
    // controller, and the HDMI block has nothing to clear.
    shared = (struct BcmDisplayHotplugShared*)INTERRUPT_RESOURCE(resources, BCM_DISPLAY_IRQ_MEM_SHARED);
    atomic_fetch_add(&shared->Deliveries, 1U);
    status = table->EventSignal(resources->HandleResource);
    if (status != OS_EOK && status != OS_EINCOMPLETE) {
        atomic_fetch_add(&shared->Failures, 1U);
    }
    return IRQSTATUS_HANDLED;
}

// Gives the reserved line its event, its handler and its counters, and turns it
// on. Every failure is logged with the name of the line.
static oserr_t
__StartHotplugLine(
    _In_ struct BcmDisplayDevice*       device,
    _In_ enum BcmDisplayHotplugLineSlot line)
{
    struct BcmDisplayHotplugWatch* watch = &device->Hotplug;
    DeviceInterrupt_t*             interrupt = &watch->Interrupts[line];
    const char*                    name = g_hotplugLineNames[line];
    oserr_t                        status;

    status = DeviceInterruptSetDescriptor(interrupt, 0U, watch->Descriptor);
    if (status != OS_EOK) {
        WARNING("bcm-display: setting the event of hot plug line %s failed (%u), the state is polled", name, status);
        return status;
    }
    status = DeviceInterruptSetHandler(interrupt, 0U, BcmDisplayHotplugFastInterrupt);
    if (status != OS_EOK) {
        WARNING("bcm-display: setting the handler of hot plug line %s failed (%u), the state is polled", name, status);
        return status;
    }
    status = DeviceInterruptAddMemoryResource(
        interrupt,
        0U,
        (uintptr_t)&watch->Shared[line],
        sizeof(watch->Shared[line]),
        0U
    );
    if (status != OS_EOK) {
        WARNING("bcm-display: adding the counters of hot plug line %s failed (%u), the state is polled", name, status);
        return status;
    }
    status = DeviceInterruptEnable(interrupt);
    if (status != OS_EOK) {
        WARNING("bcm-display: enabling hot plug line %s failed (%u), the state is polled", name, status);
    }
    return status;
}

// Finds the line by its name, reserves it and turns it on. A line that fails is
// logged once and given back.
static oserr_t
__TakeHotplugLine(
    _In_ struct BcmDisplayDevice*       device,
    _In_ const DeviceFirmwareNode_t*    node,
    _In_ enum BcmDisplayHotplugLineSlot line)
{
    DeviceInterrupt_t* interrupt = &device->Hotplug.Interrupts[line];
    const char*        name = g_hotplugLineNames[line];
    uint32_t           entry;
    uint32_t           count;
    oserr_t            status;
    oserr_t            undoStatus;

    // The position of a line differs between the boards.
    status = DeviceFirmwareNodeStringIndex(node, "interrupt-names", name, &entry, &count);
    if (status != OS_EOK) {
        WARNING("bcm-display: HDMI0 has no usable interrupt named %s (%u), the state is polled", name, status);
        return status;
    }
    status = DeviceInterruptSelectSource(interrupt, entry);
    if (status != OS_EOK) {
        WARNING("bcm-display: selecting hot plug line %s failed (%u), the state is polled", name, status);
        return status;
    }
    status = DeviceInterruptAllocate(interrupt, 1U, 1U, &count);
    if (status == OS_EOK) {
        status = __StartHotplugLine(device, line);
    } else {
        WARNING("bcm-display: reserving hot plug line %s failed (%u), the state is polled", name, status);
    }
    if (status == OS_EOK) {
        return OS_EOK;
    }

    // A line that cannot be given back now is tried again by the stop of the
    // platform (BcmDisplayHotplugLinesFree).
    undoStatus = DeviceInterruptDestroy(interrupt);
    if (undoStatus != OS_EOK) {
        ERROR("bcm-display: giving back hot plug line %s failed: %u", name, undoStatus);
    }
    return status;
}

void
BcmDisplayHotplugLinesTake(
    _In_ struct BcmDisplayDevice* device)
{
    struct BcmDisplayHotplugWatch* watch = &device->Hotplug;
    Device_t*                      hdmi = &device->Nodes[BcmDisplayNodeHdmi0]->Base;
    DeviceFirmwareNode_t           node;
    uint32_t                       taken = 0;
    oserr_t                        status;

    watch->Lines = BcmDisplayHotplugLinesMissing;
    for (uint32_t i = 0; i < BcmDisplayHotplugLineCount; i++) {
        atomic_init(&watch->Shared[i].Deliveries, 0U);
        atomic_init(&watch->Shared[i].Failures, 0U);
        DeviceInterruptInitialize(&watch->Interrupts[i], hdmi);
    }

    // main.c has logged why there is no event.
    if (watch->Descriptor < 0) {
        return;
    }

    status = DeviceFirmwareNodeRead(hdmi->Id, &node);
    if (status != OS_EOK) {
        WARNING("bcm-display %u: reading the HDMI0 firmware node failed (%u), the hot plug state is polled",
                hdmi->Id, status);
        return;
    }
    for (uint32_t i = 0; i < BcmDisplayHotplugLineCount; i++) {
        if (__TakeHotplugLine(device, &node, (enum BcmDisplayHotplugLineSlot)i) == OS_EOK) {
            taken++;
        }
    }
    DeviceFirmwareNodeDestroy(&node);

    if (taken == BcmDisplayHotplugLineCount) {
        watch->Lines = BcmDisplayHotplugLinesTaken;
        NOTICE("bcm-display %u: hot plug lines taken, hpd-connected is interrupt %u and hpd-removed interrupt %u "
               "of the HDMI0 node", hdmi->Id,
               watch->Interrupts[BcmDisplayHotplugLineConnected].SourceIndex,
               watch->Interrupts[BcmDisplayHotplugLineRemoved].SourceIndex);
    }
}

void
BcmDisplayHotplugLinesDisable(
    _In_ struct BcmDisplayDevice* device)
{
    oserr_t status;

    device->Hotplug.Lines = BcmDisplayHotplugLinesMissing;
    for (uint32_t i = 0; i < BcmDisplayHotplugLineCount; i++) {
        status = DeviceInterruptDisable(&device->Hotplug.Interrupts[i]);
        if (status != OS_EOK) {
            ERROR("bcm-display: turning off hot plug line %s failed: %u", g_hotplugLineNames[i], status);
        }
    }
}

oserr_t
BcmDisplayHotplugLinesFree(
    _In_ struct BcmDisplayDevice* device)
{
    oserr_t result = OS_EOK;
    oserr_t status;

    for (uint32_t i = 0; i < BcmDisplayHotplugLineCount; i++) {
        status = DeviceInterruptDestroy(&device->Hotplug.Interrupts[i]);
        if (status != OS_EOK) {
            ERROR("bcm-display: freeing hot plug line %s failed: %u", g_hotplugLineNames[i], status);
            if (result == OS_EOK) {
                result = status;
            }
        }
    }
    return result;
}

uint32_t
BcmDisplayHotplugDeliveries(
    _In_ struct BcmDisplayDevice*       device,
    _In_ enum BcmDisplayHotplugLineSlot line)
{
    struct BcmDisplayHotplugShared* shared = &device->Hotplug.Shared[line];
    uint32_t                        deliveries;
    uint32_t                        failures;

    deliveries = atomic_exchange(&shared->Deliveries, 0U);
    failures = atomic_exchange(&shared->Failures, 0U);
    if (failures != 0) {
        ERROR("bcm-display: the fast handler of hot plug line %s could not signal %u times",
              g_hotplugLineNames[line], failures);
    }
    return deliveries;
}
