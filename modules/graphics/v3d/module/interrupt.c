/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * V3D module: the fast interrupt handler, its registration and taking the
 * bits it collected.
 *
 * V3D 4.2 has one interrupt line for the hub and core0. V3D 7.1 has one for
 * each, the hub line first. Every line gets the same handler, which reads
 * both blocks, as graphics/v3d_registers.h allows. The handler only
 * acknowledges and collects. The worker hands the bits to the hardware
 * library later (V3dDeviceStep in service.c).
 */

#include <ddk/utils.h>

#include "device.h"

DDK_IRQ_HANDLER
irqstatus_t
V3dFastInterrupt(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    InterruptResourceTable_t*  resources = context;
    struct V3dInterruptShared* shared;
    DeviceIo_t*                hub;
    DeviceIo_t*                core;
    uint32_t                   coreBits;
    uint32_t                   hubBits;
    oserr_t                    signalStatus;
    unsigned int               failures = 0;

    // This handler runs in the kernel's interrupt context. It can reach only
    // its registered resources and the function table, so it uses no module
    // globals, calls no function of its own or of a library, and has no
    // string literals. The atomic operations compile to inline instructions:
    // AArch64 builds pass -mno-outline-atomics
    // (cmake/aarch64PlatformConfig.cmake).
    hub = INTERRUPT_IOSPACE(resources, V3D_INTERRUPT_IO_HUB);
    core = INTERRUPT_IOSPACE(resources, V3D_INTERRUPT_IO_CORE);
    shared = (struct V3dInterruptShared*)INTERRUPT_RESOURCE(resources, V3D_INTERRUPT_MEMORY_BITS);

    // Acknowledge exactly the bits that were read. A bit raised after the
    // read stays set and raises the line again. The library unmasks only the
    // bits it handles and ignores the others, so nothing is filtered here.
    coreBits = (uint32_t)table->ReadIoSpace(core, V3D_INT_STATUS, sizeof(uint32_t));
    if (coreBits != 0 && table->WriteIoSpace(core, V3D_INT_CLEAR, coreBits, sizeof(uint32_t)) != OS_EOK) {
        failures++;
    }
    hubBits = (uint32_t)table->ReadIoSpace(hub, V3D_INT_STATUS, sizeof(uint32_t));
    if (hubBits != 0 && table->WriteIoSpace(hub, V3D_INT_CLEAR, hubBits, sizeof(uint32_t)) != OS_EOK) {
        failures++;
    }
    if (coreBits == 0 && hubBits == 0) {
        return IRQSTATUS_NOT_HANDLED;
    }

    // The bits are stored before the signal, so the worker finds them when
    // it wakes. EventSignal returns OS_EINCOMPLETE when it raised the event
    // and OS_EOK when the event was raised already. Both mean signalled.
    atomic_fetch_or(&shared->CoreBits, coreBits);
    atomic_fetch_or(&shared->HubBits, hubBits);
    signalStatus = table->EventSignal(resources->HandleResource);
    if (signalStatus != OS_EOK && signalStatus != OS_EINCOMPLETE) {
        failures++;
    }

    // The handler cannot log. The module reports the count when it takes the
    // bits (V3dInterruptTake).
    if (failures != 0) {
        atomic_fetch_add(&shared->Failures, failures);
    }
    return IRQSTATUS_HANDLED;
}

static oserr_t
__RegisterLine(
    _In_ struct V3dDevice* device,
    _In_ uint32_t          line)
{
    DeviceInterrupt_t* object = &device->Interrupt.Lines[line];
    uuid_t             deviceId = device->Platform->Base.Id;
    uint32_t           count;
    oserr_t            status;

    // Line i is entry i of the node's "interrupts" property. A platform
    // source has one vector, vector 0, and every setter below names it.
    status = DeviceInterruptSelectSource(object, line);
    if (status != OS_EOK) {
        ERROR("V3D %u: selecting interrupt line %u failed: %u", deviceId, line, status);
        return status;
    }
    status = DeviceInterruptAllocate(object, 1, 1, &count);
    if (status != OS_EOK) {
        ERROR("V3D %u: reserving interrupt line %u failed: %u", deviceId, line, status);
        return status;
    }
    status = DeviceInterruptSetDescriptor(object, 0, device->EventDescriptor);
    if (status != OS_EOK) {
        ERROR("V3D %u: setting the event of interrupt line %u failed: %u", deviceId, line, status);
        return status;
    }
    status = DeviceInterruptSetHandler(object, 0, V3dFastInterrupt);
    if (status != OS_EOK) {
        ERROR("V3D %u: setting the handler of interrupt line %u failed: %u", deviceId, line, status);
        return status;
    }

    // The resources take the first free slot in this order, which gives the
    // indices V3D_INTERRUPT_IO_HUB, V3D_INTERRUPT_IO_CORE and
    // V3D_INTERRUPT_MEMORY_BITS the handler uses.
    status = DeviceInterruptAddIoResource(object, 0, &device->Hub);
    if (status != OS_EOK) {
        ERROR("V3D %u: adding the hub block to interrupt line %u failed: %u", deviceId, line, status);
        return status;
    }
    status = DeviceInterruptAddIoResource(object, 0, &device->Core);
    if (status != OS_EOK) {
        ERROR("V3D %u: adding the core0 block to interrupt line %u failed: %u", deviceId, line, status);
        return status;
    }
    status = DeviceInterruptAddMemoryResource(
        object,
        0,
        (uintptr_t)&device->Interrupt.Shared,
        sizeof(device->Interrupt.Shared),
        0
    );
    if (status != OS_EOK) {
        ERROR("V3D %u: adding the shared memory to interrupt line %u failed: %u", deviceId, line, status);
        return status;
    }

    status = DeviceInterruptEnable(object);
    if (status != OS_EOK) {
        ERROR("V3D %u: enabling interrupt line %u failed: %u", deviceId, line, status);
    }
    return status;
}

oserr_t
V3dInterruptRegister(
    _In_ struct V3dDevice* device)
{
    uint32_t line;
    oserr_t  status;
    oserr_t  undoStatus;

    // Every line is initialized before the first one is set up, so a destroy
    // after a failure finds each line either set up in part or empty.
    atomic_init(&device->Interrupt.Shared.CoreBits, 0);
    atomic_init(&device->Interrupt.Shared.HubBits, 0);
    atomic_init(&device->Interrupt.Shared.Failures, 0);
    for (line = 0; line < device->Variant->InterruptLines; line++) {
        DeviceInterruptInitialize(&device->Interrupt.Lines[line], &device->Platform->Base);
    }

    for (line = 0; line < device->Variant->InterruptLines; line++) {
        status = __RegisterLine(device, line);
        if (status != OS_EOK) {
            undoStatus = V3dInterruptDestroy(device);
            if (undoStatus != OS_EOK) {
                ERROR("V3D %u: undoing the interrupt lines failed: %u", device->Platform->Base.Id, undoStatus);
            }
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
V3dInterruptDestroy(
    _In_ struct V3dDevice* device)
{
    uint32_t line;
    oserr_t  status;

    // Destroy waits for a running handler and accepts a line that holds
    // nothing, so a retry after a failure can go over every line again.
    for (line = 0; line < device->Variant->InterruptLines; line++) {
        status = DeviceInterruptDestroy(&device->Interrupt.Lines[line]);
        if (status != OS_EOK) {
            ERROR("V3D %u: giving back interrupt line %u failed: %u", device->Platform->Base.Id, line, status);
            return status;
        }
    }
    return OS_EOK;
}

void
V3dInterruptTake(
    _In_  struct V3dDevice* device,
    _Out_ uint32_t*         coreBitsOut,
    _Out_ uint32_t*         hubBitsOut)
{
    unsigned int failures;

    *coreBitsOut = atomic_exchange(&device->Interrupt.Shared.CoreBits, 0);
    *hubBitsOut = atomic_exchange(&device->Interrupt.Shared.HubBits, 0);
    failures = atomic_exchange(&device->Interrupt.Shared.Failures, 0);
    if (failures != 0) {
        ERROR("V3D %u: the fast handler failed %u register writes or event signals",
            device->Platform->Base.Id, failures);
    }
}
