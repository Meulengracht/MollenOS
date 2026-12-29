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
 * x86 Local APIC platform message interrupt (MSI/MSI-X) controller backend.
 */

//#define __TRACE

#include <x86/layout.h>
#include <arch/x86/arch.h>
#include <debug.h>
#include <interrupts/controller.h>
#include <machine.h>
#include <x86/apic.h>

static uint32_t
__ApicMessageCapacity(
    _In_ void* context)
{
    (void)context;
    // Ensure that MSI can be used only when the APIC is initialized and the system supports it.
    if (ApicIsInitialized() != OS_EOK || GetApicInterruptMode() == InterruptMode_PIC ||
        GetMachine()->Processor.Cores == NULL ||
        CpuCoreId(GetMachine()->Processor.Cores) >= 255) {
        return 0;
    }

    return INTERRUPT_SOFTWARE_END - INTERRUPT_SOFTWARE_BASE;
}

static oserr_t
__ApicMessageAllocateOrdinal(
    _In_    void*                          context,
    _In_    uint32_t                       ordinal,
    _InOut_ InterruptControllerResource_t* resource)
{
    uint32_t count = __ApicMessageCapacity(context);
    uint32_t vector;

    if (resource == NULL) {
        return OS_EINVALPARAMS;
    }

    if (count == 0) {
        return OS_ENOTSUPPORTED;
    }

    if (ordinal >= count) {
        return OS_EINVALPARAMS;
    }

    vector = INTERRUPT_SOFTWARE_BASE + ordinal;
    resource->TableIndex = (uuid_t)vector;
    resource->Line = (int)vector;

    // Physical destination, fixed delivery, edge triggered. Route to the BSP
    // until affinity and CPU hotplug can update both routing and PCI messages.

    // MSI Message Address Register (0xFEE00000 LAPIC)
    // Bits 31-20: Must be 0xFEE
    // Bits 19-12: Destination ID
    // Bits 11-04: Reserved
    // Bit      3: 0 = Destination is ONE CPU, 1 = Destination is Group
    // Bit      2: Destination Mode (1 Logical, 0 Physical)
    // Bits 00-01: X
    resource->Message.Address = 0xFEE00000ULL | ((uint64_t)CpuCoreId(GetMachine()->Processor.Cores) << 12U);

    // Message Data Register Format
    // Bits 31-16: Reserved
    // Bit     15: Trigger Mode (1 Level, 0 Edge)
    // Bit     14: If edge, this is not used, if level, 1 = Assert, 0 = Deassert
    // Bits 13-11: Reserved
    // Bits 10-08: Delivery Mode, standard
    // Bits 07-00: Vector
    resource->Message.Data = vector;
    return OS_EOK;
}

static oserr_t
__ApicMessageSetEnabled(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    // Local APIC message vectors are edge triggered and always accepted by the
    // CPU interface; the interrupt core gates handler dispatch itself.
    (void)context;
    (void)resource;
    (void)enable;
    return OS_EOK;
}

static oserr_t
__ApicMessageRelease(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  retire)
{
    // The platform has no separately allocated remapping resources. Its vector
    // slot, including permanent retirement, belongs to the common core.
    (void)context;
    (void)resource;
    (void)retire;
    return OS_EOK;
}

oserr_t
X86InterruptRegisterMessageController(void)
{
    const InterruptMessageControllerIdentity_t source = {
        .Version = 1,
        .Kind = InterruptMessageControllerKindPlatform
    };
    const struct InterruptMessageBackend backend = {
        .Operations = {
            .Capacity = __ApicMessageCapacity,
            .AllocateOrdinal = __ApicMessageAllocateOrdinal,
            .SetEnabled = __ApicMessageSetEnabled,
            .Release = __ApicMessageRelease
        }
    };
    oserr_t status;
    uuid_t  controllerId;

    if (__ApicMessageCapacity(NULL) == 0) {
        TRACE("X86InterruptRegisterMessageController: no platform message vectors");
        return OS_EOK;
    }

    status = InterruptMessageControllerCreate(&source, &backend, &controllerId);
    if (status != OS_EOK) {
        ERROR("X86InterruptRegisterMessageController: InterruptMessageControllerCreate failed: %u", status);
        return status;
    }
    TRACE("X86InterruptRegisterMessageController: platform message controller %u", controllerId);
    return OS_EOK;
}
