/**
 * MollenOS
 *
 * Copyright 2018, Philip Meulengracht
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
 * Runtime interrupt routing across line and message controllers.
 * Every hardware step goes through the operations of the controller. A software
 * interrupt has no controller, so the functions here answer for it themselves.
 */

//#define __TRACE

#include <arch/interrupts.h>
#include <debug.h>
#include <string.h>

#include "internal.h"

// Counts a system line from the first line of its controller.
static int
__GetControllerLine(
    _In_ const SystemInterruptController_t* controller,
    _In_ int                                systemLine)
{
    return systemLine - controller->Line.InterruptLineBase;
}

// Logs why a line can't be resolved. A line of a list (INTERRUPT_VECTOR) that
// can't be used is no error, as the caller leaves it out and tries the next one.
#define __LOG_RESOLVE_FAILURE(flags, ...) \
    do { \
        if ((flags) & INTERRUPT_VECTOR) { \
            TRACE(__VA_ARGS__); \
        } else { \
            ERROR(__VA_ARGS__); \
        } \
    } while (0)

// Finds the controller and the table slot of the line in descriptor. A controller
// with a Resolve operation gives the slots of its own lines. Every other line gets
// its slot from the architecture, which can also move the line, for example with a
// MADT interrupt source override. The descriptor then gets the new line and its
// trigger flags. Nothing changes on failure.
static oserr_t
__ResolveLine(
    _InOut_ InterruptDescriptor_t*        descriptor,
    _In_    unsigned int                  flags,
    _Out_   SystemInterruptController_t** controllerOut,
    _Out_   uint32_t*                     tableIndexOut)
{
    SystemInterruptController_t* controller;
    uint32_t                     tableIndex;
    unsigned int                 acpiConform = descriptor->AcpiConform;
    int                          line = descriptor->Line;
    int                          controllerLine;
    oserr_t                      status;

    controller = InterruptControllerLookupByLine(line);
    if (controller != NULL && controller->Line.Operations.Resolve != NULL) {
        controllerLine = __GetControllerLine(controller, line);
        status = controller->Line.Operations.Resolve(controller->Line.Context, controllerLine, &tableIndex);
        if (status != OS_EOK) {
            __LOG_RESOLVE_FAILURE(flags, "InterruptControllerResolve: Resolve controller %u, line %d failed: %u",
                                  controller->Id, controllerLine, status);
            return status;
        }
    } else {
        status = ArchInterruptTranslateLine(&line, &acpiConform, &tableIndex);
        if (status != OS_EOK) {
            __LOG_RESOLVE_FAILURE(flags, "InterruptControllerResolve: ArchInterruptTranslateLine line %d, "
                                  "flags 0x%x failed: %u", descriptor->Line, flags, status);
            return status;
        }

        // The line may have moved, so look its controller up again. Without a
        // controller nothing could ever enable the line.
        controller = InterruptControllerLookupByLine(line);
        if (controller == NULL) {
            __LOG_RESOLVE_FAILURE(flags, "InterruptControllerResolve: no interrupt controller has line %d "
                                  "(flags 0x%x)", line, flags);
            return OS_ENOTSUPPORTED;
        }
    }

    descriptor->Line = line;
    descriptor->AcpiConform = acpiConform;
    *controllerOut = controller;
    *tableIndexOut = tableIndex;
    return OS_EOK;
}

oserr_t
InterruptControllerResolve(
    _InOut_ InterruptDescriptor_t*         descriptor,
    _In_    unsigned int                   flags,
    _Out_   InterruptControllerResource_t* resource)
{
    SystemInterruptController_t* controller = NULL;
    uint32_t                     tableIndex;
    oserr_t                      status;

    TRACE("InterruptControllerResolve(line=%d, pin=%d, flags=0x%x)",
          descriptor->Line, descriptor->Pin, flags);
    memset(resource, 0, sizeof(*resource));

    // The line of a software interrupt is its table index already. The core has
    // picked it (kernel/interrupts/core/select.c), and it has no controller.
    if (flags & INTERRUPT_SOFT) {
        tableIndex = (uint32_t)descriptor->Line;
    } else {
        status = __ResolveLine(descriptor, flags, &controller, &tableIndex);
        if (status != OS_EOK) {
            return status;
        }
    }

    resource->Controller = controller;
    resource->TableIndex = tableIndex;
    resource->Flags = flags;
    resource->Line = descriptor->Line;
    resource->ControllerLine = controller != NULL ?
        __GetControllerLine(controller, descriptor->Line) : INTERRUPT_NONE;
    resource->Pin = descriptor->Pin;
    resource->AcpiConform = descriptor->AcpiConform;
    TRACE("InterruptControllerResolve: table index %u, controller %u",
          resource->TableIndex, controller != NULL ? controller->Id : UUID_INVALID);
    return OS_EOK;
}

oserr_t
InterruptControllerAllocateMessage(
    _In_  SystemInterruptController_t*   controller,
    _In_  uint32_t                       ordinal,
    _In_  unsigned int                   flags,
    _Out_ InterruptControllerResource_t* resource)
{
    const struct InterruptMessageBackend* backend = &controller->Message.Backend;
    uint32_t                              capacity;
    oserr_t                               status;

    TRACE("InterruptControllerAllocateMessage(controller=%u, ordinal=%u, flags=0x%x)",
          controller->Id, ordinal, flags);
    capacity = backend->Operations.Capacity(backend->Context);
    if (ordinal >= capacity) {
        WARNING("InterruptControllerAllocateMessage: ordinal %u exceeds controller %u capacity %u",
                ordinal, controller->Id, capacity);
        return OS_EINVALPARAMS;
    }
    memset(resource, 0, sizeof(*resource));
    resource->Controller = controller;
    resource->Flags = flags;
    resource->ControllerLine = INTERRUPT_NONE;
    resource->Pin = INTERRUPT_NONE;
    status = backend->Operations.AllocateOrdinal(
        backend->Context,
        ordinal,
        resource
    );
    if (status != OS_EOK) {
        if (status == OS_EBUSY || status == OS_ENOTSUPPORTED) {
            TRACE("InterruptControllerAllocateMessage: controller %u ordinal %u unavailable: %u",
                  controller->Id, ordinal, status);
        } else {
            ERROR("InterruptControllerAllocateMessage: AllocateOrdinal controller %u ordinal %u failed: %u",
                  controller->Id, ordinal, status);
        }
        return status;
    }
    TRACE("InterruptControllerAllocateMessage: controller %u, table index %u, message 0x%llx/0x%x",
          controller->Id, resource->TableIndex,
          (unsigned long long)resource->Message.Address, resource->Message.Data);
    return OS_EOK;
}

static oserr_t
__SetLineEnabled(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    const SystemInterruptLineController_t* controller = &resource->Controller->Line;
    oserr_t                                status;

    status = controller->Operations.SetEnabled(controller->Context, resource, enable);
    if (status != OS_EOK) {
        ERROR("InterruptControllerSetEnabled: SetEnabled line controller %u, line %d (controller line %d), "
              "enable %d failed: %u",
              resource->Controller->Id, resource->Line, resource->ControllerLine, enable, status);
    }
    return status;
}

oserr_t
InterruptControllerSetEnabled(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    const struct InterruptMessageBackend* backend;
    oserr_t                               status;

    TRACE("InterruptControllerSetEnabled(line=%d, index=%u, enable=%d)",
          resource->Line, resource->TableIndex, enable);

    // A software interrupt is delivered as soon as a CPU raises it. The
    // interrupt core only calls its handler while it is enabled.
    if (resource->Controller == NULL) {
        return OS_EOK;
    }

    if (resource->Controller->Type == SystemInterruptControllerLine) {
        return __SetLineEnabled(resource, enable);
    }
    backend = &resource->Controller->Message.Backend;
    status = backend->Operations.SetEnabled(backend->Context, resource, enable);
    if (status != OS_EOK) {
        ERROR("InterruptControllerSetEnabled: SetEnabled controller %u, index %u, enable %d failed: %u",
              resource->Controller->Id, resource->TableIndex, enable, status);
    }
    return status;
}

// Only messages can be retired (InterruptRelease refuses it for every other
// reservation), so a line is always released. A controller without a Release
// operation keeps nothing for a reservation.
static oserr_t
__ReleaseLine(
    _In_ const InterruptControllerResource_t* resource)
{
    const SystemInterruptLineController_t* controller = &resource->Controller->Line;
    oserr_t                                status;

    if (controller->Operations.Release == NULL) {
        return OS_EOK;
    }

    status = controller->Operations.Release(controller->Context, resource);
    if (status != OS_EOK) {
        ERROR("InterruptControllerRelease: Release line controller %u, line %d (controller line %d) failed: %u",
              resource->Controller->Id, resource->Line, resource->ControllerLine, status);
    }
    return status;
}

oserr_t
InterruptControllerRelease(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  retire)
{
    const struct InterruptMessageBackend* backend;
    oserr_t                               status;

    TRACE("InterruptControllerRelease(line=%d, index=%u, retire=%d)",
          resource->Line, resource->TableIndex, retire);

    // A software interrupt takes nothing that a release would have to give back.
    if (resource->Controller == NULL) {
        return OS_EOK;
    }

    if (resource->Controller->Type == SystemInterruptControllerLine) {
        return __ReleaseLine(resource);
    }
    backend = &resource->Controller->Message.Backend;
    status = backend->Operations.Release(backend->Context, resource, retire);
    if (status != OS_EOK) {
        ERROR("InterruptControllerRelease: Release controller %u, index %u, retire %d failed: %u",
              resource->Controller->Id, resource->TableIndex, retire, status);
    }
    return status;
}

oserr_t
InterruptControllerCheckOneShot(
    _In_ const InterruptControllerResource_t* resource)
{
    const SystemInterruptLineController_t* controller;

    if (resource == NULL || resource->Controller == NULL ||
        resource->Controller->Type != SystemInterruptControllerLine) {
        WARNING("InterruptControllerCheckOneShot: line %d is not a line of a line controller",
                resource != NULL ? resource->Line : INTERRUPT_NONE);
        return OS_ENOTSUPPORTED;
    }

    // A controller has all three one-shot operations or none.
    controller = &resource->Controller->Line;
    if (controller->Operations.CheckOneShot == NULL) {
        WARNING("InterruptControllerCheckOneShot: controller %u of line %d can't mask a line",
                resource->Controller->Id, resource->Line);
        return OS_ENOTSUPPORTED;
    }
    return controller->Operations.CheckOneShot(controller->Context, resource);
}

void
InterruptControllerMaskLine(
    _In_ const InterruptControllerResource_t* resource)
{
    // Only a one-shot line is masked, and InterruptControllerCheckOneShot
    // accepts only a line whose controller has the one-shot operations.
    // Controllers live until shutdown and never change, so this takes no lock
    // and is safe in interrupt context.
    const SystemInterruptLineController_t* controller = &resource->Controller->Line;

    controller->Operations.Mask(controller->Context, resource);
}

void
InterruptControllerUnmaskLine(
    _In_ const InterruptControllerResource_t* resource)
{
    // The same rules as in InterruptControllerMaskLine.
    const SystemInterruptLineController_t* controller = &resource->Controller->Line;

    controller->Operations.Unmask(controller->Context, resource);
}
