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
 */

//#define __TRACE

#include <os/types/interrupt_group.h>
#include <bus/rp1/child.h>
#include <bus/rp1/dma.h>
#include <bus/pci/device.h>
#include <bus/pci/host.h>
#include <internal/_syscalls.h>
#include <ddk/utils.h>
#include <stdlib.h>

#include "runtime-private.h"
#include <bus/rp1/registers.h>

static oserr_t
__Rp1ValidateChildren(
    _In_ struct Rp1Bus* bus)
{
    const struct FdtRp1Interrupt* interrupt;
    struct PciDmaDescription      dma;
    struct Rp1Child*              child;
    oserr_t                       status;
    uint8_t                       used[FDT_RP1_INTERRUPT_COUNT] = { 0 };

    TRACE("__Rp1ValidateChildren(bus=%p, children=%u)", bus, bus->ChildCount);
    for (child = bus->Children; child != NULL; child = child->Next) {
        status = Rp1GetDmaDescription(bus->Parent, child->Firmware.NodeOffset, &dma);
        if (status != OS_EOK) {
            ERROR("__Rp1ValidateChildren: Rp1GetDmaDescription node %u failed: %u",
                  child->Firmware.NodeOffset, status);
            return status;
        }
        
        // DMA requires a registered host before a child can access memory.
        if (dma.Host.HostId == UUID_INVALID) {
            WARNING("__Rp1ValidateChildren: node %u has no registered DMA host", child->Firmware.NodeOffset);
            return OS_ENOTSUPPORTED;
        }
        
        if (dma.CachePolicy == DmDmaCacheUnknown || dma.Map.Count == 0) {
            WARNING("__Rp1ValidateChildren: node %u has unsupported DMA cache policy %u or empty map (%u ranges)",
                    child->Firmware.NodeOffset, dma.CachePolicy, dma.Map.Count);
            return OS_ENOTSUPPORTED;
        }
        
        for (unsigned int i = 0; i < child->Firmware.InterruptCount; i++) {
            interrupt = &child->Firmware.Interrupts[i];
            
            // Before allocating runtime state, check that the source uses the
            // RP1 controller and its number fits the interrupt table.
            if (interrupt->Controller != child->Firmware.Controller ||
                interrupt->Number >= FDT_RP1_INTERRUPT_COUNT) {
                WARNING("__Rp1ValidateChildren: node %u interrupt %u has controller %u, source %u (expected controller %u)",
                        child->Firmware.NodeOffset, i, interrupt->Controller,
                        interrupt->Number, child->Firmware.Controller);
                return OS_EINVALPARAMS;
            }
            
            if (interrupt->Type != RP1_TRIGGER_RISING_EDGE && interrupt->Type != RP1_TRIGGER_LEVEL_HIGH) {
                WARNING("__Rp1ValidateChildren: node %u source %u has unsupported type %u",
                        child->Firmware.NodeOffset, interrupt->Number, interrupt->Type);
                return OS_ENOTSUPPORTED;
            }
            
            if (used[interrupt->Number]) {
                // Each source can be used by only one child, so two drivers cannot
                // configure or release the same interrupt.
                WARNING("__Rp1ValidateChildren: node %u duplicates source %u",
                        child->Firmware.NodeOffset, interrupt->Number);
                return OS_ENOTSUPPORTED;
            }
            
            used[interrupt->Number] = 1;
        }
    }
    return OS_EOK;
}

oserr_t
Rp1RuntimePrepareRemoval(
    _InOut_ struct Rp1Bus* bus)
{
    struct Rp1Child* child;

    // Before removal, the drivers of the children must give back their
    // clocks and pin states, and all DMA references must be
    // released. The clock block and the GPIO block
    // must keep working as controllers while other devices hold their
    // clocks, pin states or GPIO lines. Keep requests available until that
    // cleanup is done, even if the device has stopped. A child whose request
    // runs may be part way through such a setup, and the state of the bus
    // must not change under that request, so it keeps the bus as well.
    for (child = bus->Children; child != NULL; child = child->Next) {
        if (DmConsumerIsBusy(&child->Consumer)) {
            TRACE("Rp1RuntimePrepareRemoval: node %u has a request running", child->Firmware.NodeOffset);
            return OS_EBUSY;
        }

        if (Rp1ChildHoldsDependencies(child) || child->Resources.DmaReferences != 0) {
            return OS_EBUSY;
        }

        if (Rp1ChildControllerInUse(child)) {
            TRACE("Rp1RuntimePrepareRemoval: node %u works as a controller that other devices still use",
                  child->Firmware.NodeOffset);
            return OS_EBUSY;
        }
    }

    TRACE("Rp1RuntimePrepareRemoval(bus=%p)", bus);
    if (bus->Runtime == NULL) {
        return OS_EOK;
    }

    // Every child must release its interrupts before removal can block new
    // reservations.
    for (unsigned int i = 0; i < FDT_RP1_INTERRUPT_COUNT; i++) {
        if (bus->Runtime->Sources[i].Owner != NULL) {
            TRACE("Rp1RuntimePrepareRemoval: source %u kept by device %u, allocation %u, principal %u",
                  i, bus->Runtime->Sources[i].Owner->DeviceId,
                  bus->Runtime->Sources[i].Allocation, bus->Runtime->Sources[i].Principal);
            return OS_EBUSY;
        }
    }
    
    // A runtime that finished setup moves to Rp1BusRemoving. One that never
    // finished, or whose stop has started, moves to or stays in Rp1BusStopping.
    if (Rp1BusIsSetUp(bus)) {
        bus->State = Rp1BusRemoving;
    } else {
        bus->State = Rp1BusStopping;
    }
    return OS_EOK;
}

oserr_t
Rp1RuntimeStop(
    _InOut_ struct Rp1Bus* bus)
{
    struct Rp1Runtime* runtime = bus->Runtime;
    oserr_t            status;

    TRACE("Rp1RuntimeStop(bus=%p, runtime=%p)", bus, runtime);
    if (runtime == NULL) {
        return OS_EOK;
    }

    // Children must release their sources before the runtime can stop.
    // Once they are released, block new reservations before stopping delivery.
    status = Rp1RuntimePrepareRemoval(bus);
    if (status != OS_EOK) {
        TRACE("Rp1RuntimeStop: Rp1RuntimePrepareRemoval bus %p failed: %u", bus, status);
        return status;
    }
    bus->State = Rp1BusStopping;

    // Stop PCI message delivery before removing interrupt vectors and shared
    // mappings. Release the kernel group last. If a step fails, keep the
    // remaining resources so a later stop can retry the cleanup sequence.
    status = Rp1PciMessagesQuiesce(runtime);
    if (status != OS_EOK) {
        ERROR("Rp1RuntimeStop: Rp1PciMessagesQuiesce bus %p failed: %u", bus, status);
        return status;
    }
    
    status = Rp1InterruptDestroy(&runtime->Controller);
    if (status != OS_EOK) {
        ERROR("Rp1RuntimeStop: Rp1InterruptDestroy bus %p failed: %u", bus, status);
        return status;
    }
    
    status = Rp1CompletionsStop(runtime);
    if (status != OS_EOK) {
        ERROR("Rp1RuntimeStop: Rp1CompletionsStop bus %p failed: %u", bus, status);
        return status;
    }
    
    status = Rp1PciMessagesStop(runtime);
    if (status != OS_EOK) {
        ERROR("Rp1RuntimeStop: Rp1PciMessagesStop bus %p failed: %u", bus, status);
        return status;
    }
    
    if (runtime->Pci.Allocation != UUID_INVALID) {
        status = Syscall_InterruptRelease(runtime->Pci.Allocation);
        if (status != OS_EOK) {
            ERROR("Rp1RuntimeStop: Syscall_InterruptRelease allocation %u failed: %u",
                  runtime->Pci.Allocation, status);
            return status;
        }
        runtime->Pci.Allocation = UUID_INVALID;
    }
    free(runtime);
    
    bus->Runtime = NULL;
    bus->State = Rp1BusStopped;
    TRACE("Rp1RuntimeStop: bus %p runtime released", bus);
    return OS_EOK;
}

// Finishes an earlier shutdown and checks that the host has a message
// controller and that every child's firmware and DMA settings are valid.
// Allocates nothing.
static oserr_t
__Rp1CheckStart(
    _InOut_ struct Rp1Bus* bus)
{
    oserr_t status;

    status = Rp1RuntimeStop(bus);
    if (status != OS_EOK) {
        WARNING("__Rp1CheckStart: Rp1RuntimeStop bus %p failed: %u", bus, status);
        return status;
    }
    
    if (PciHostGetInterruptControllerId(bus->Parent->Host) == UUID_INVALID) {
        WARNING("__Rp1CheckStart: bus %p host has no message controller", bus);
        return OS_ENOTSUPPORTED;
    }
    
    status = __Rp1ValidateChildren(bus);
    if (status != OS_EOK) {
        WARNING("__Rp1CheckStart: __Rp1ValidateChildren bus %p failed: %u", bus, status);
        return status;
    }
    return OS_EOK;
}

// Allocates the shared disabled message, starts PCI message delivery and
// sets up RP1 interrupt routing. On failure the parts done so far stay in
// runtime for Rp1RuntimeStop to undo.
static oserr_t
__Rp1StartMessages(
    _InOut_ struct Rp1Bus*     bus,
    _InOut_ struct Rp1Runtime* runtime)
{
    InterruptGroupResult_t    result;
    struct Rp1InterruptParent parent;
    oserr_t                   status;

    InterruptGroupRequest_t request = {
        .Minimum = 1,
        .Optimal = 1,
        .Kind = InterruptSourceMessage
    };

    request.ControllerID = PciHostGetInterruptControllerId(bus->Parent->Host);
    
    // Point unused MSI-X entries at one disabled message. Each child driver
    // sets up its own interrupt group and kernel handler.
    status = Syscall_InterruptAllocate(&request, &result);
    if (status != OS_EOK) {
        ERROR("__Rp1StartMessages: Syscall_InterruptAllocate controller %u failed: %u",
              request.ControllerID, status);
        return status;
    }
    
    runtime->Pci.Allocation = result.Handle;
    
    status = Rp1PciMessagesStart(runtime);
    if (status != OS_EOK) {
        ERROR("__Rp1StartMessages: Rp1PciMessagesStart allocation %u failed: %u",
              runtime->Pci.Allocation, status);
        return status;
    }

    parent = (struct Rp1InterruptParent){
        .Context = runtime,
        .VectorCount = FDT_RP1_INTERRUPT_COUNT,
        .Mask = Rp1SourceMask,
        .Unmask = Rp1SourceUnmask
    };
    
    // Set up RP1 routing only after PCI message delivery is ready. Keep each
    // interrupt disabled until its routing is configured.
    status = Rp1InterruptInitialize(
        &runtime->Controller,
        &runtime->Pci.Apbs,
        &parent
    );
    if (status != OS_EOK) {
        ERROR("__Rp1StartMessages: Rp1InterruptInitialize bus %p failed: %u", bus, status);
        return status;
    }
    return OS_EOK;
}

// Configures the trigger type of every child interrupt and starts completion
// handling for level-triggered ones. On failure the sources done so far stay
// configured for Rp1RuntimeStop to undo.
static oserr_t
__Rp1ConfigureChildren(
    _InOut_ struct Rp1Bus*     bus,
    _InOut_ struct Rp1Runtime* runtime)
{
    const struct FdtRp1Interrupt* interrupt;
    struct Rp1Child*              child;
    unsigned int                  i;
    oserr_t                       status;

    for (child = bus->Children; child != NULL; child = child->Next) {
        for (i = 0; i < child->Firmware.InterruptCount; i++) {
            interrupt = &child->Firmware.Interrupts[i];
            
            // All child interrupts must be configured before Rp1BusRunning
            // allows drivers to use the runtime.
            status = Rp1InterruptConfigure(
                &runtime->Controller,
                interrupt->Number,
                interrupt->Type
            );
            if (status != OS_EOK) {
                ERROR("__Rp1ConfigureChildren: Rp1InterruptConfigure node %u, source %u, type %u failed: %u",
                      child->Firmware.NodeOffset, interrupt->Number, interrupt->Type, status);
                return status;
            }
            
            if (interrupt->Type == RP1_TRIGGER_LEVEL_HIGH) {
                // Register the completion callback for level-triggered
                // interrupts before a driver can request one.
                status = Rp1CompletionStart(runtime, interrupt->Number);
                if (status != OS_EOK) {
                    ERROR("__Rp1ConfigureChildren: Rp1CompletionStart node %u, source %u failed: %u",
                          child->Firmware.NodeOffset, interrupt->Number, status);
                    return status;
                }
            }
        }
    }
    return OS_EOK;
}

// Steps:
// 1. Reuse a running runtime, or finish shutdown and check the bus
//    (__Rp1CheckStart).
// 2. Allocate the runtime and mark the bus as starting.
// 3. Start message delivery and interrupt routing (__Rp1StartMessages).
// 4. Configure every child interrupt (__Rp1ConfigureChildren).
// 5. Mark the bus as running.
// Drivers can use the runtime only after step 5, when every interrupt is
// configured. A failure after step 2 stops the runtime again.
oserr_t
Rp1RuntimeStart(
    _InOut_ struct Rp1Bus* bus)
{
    struct Rp1Runtime* runtime;
    oserr_t            status;
    oserr_t            cleanup;
    
    TRACE("Rp1RuntimeStart(bus=%p, state=%u)", bus, bus->State);
    // A ready runtime can be reused while it accepts requests. If shutdown has
    // started, finish it before allocating resources or registering callbacks.
    if (Rp1BusAcceptsRequests(bus)) {
        return OS_EOK;
    }
    
    status = __Rp1CheckStart(bus);
    if (status != OS_EOK) {
        return status;
    }

    // Firmware and DMA settings must be valid before PCI bus mastering allows
    // devices to access memory.
    runtime = calloc(1, sizeof(*runtime));
    if (runtime == NULL) {
        ERROR("Rp1RuntimeStart: runtime allocation failed for bus %p", bus);
        return OS_EOOM;
    }
    bus->Runtime = runtime;
    bus->State = Rp1BusStarting;
    runtime->Bus = bus;

    status = __Rp1StartMessages(bus, runtime);
    if (status != OS_EOK) {
        goto error;
    }

    status = __Rp1ConfigureChildren(bus, runtime);
    if (status != OS_EOK) {
        goto error;
    }

    bus->State = Rp1BusRunning;
    TRACE("Rp1RuntimeStart: bus %p ready, allocation %u, children %u",
          bus, runtime->Pci.Allocation, bus->ChildCount);
    return OS_EOK;

error:
    cleanup = Rp1RuntimeStop(bus);
    if (cleanup != OS_EOK) {
        ERROR("Rp1RuntimeStart: Rp1RuntimeStop bus %p failed during rollback: %u (setup status %u); runtime kept",
              bus, cleanup, status);
    }
    return status;
}
