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
 * bcm-display Pixel Valve frame interrupt handler and line registration.
 */

#include <ddk/utils.h>

#include "device.h"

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
