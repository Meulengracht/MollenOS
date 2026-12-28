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
 * Line controller registration, lookup, validation, and ACPI GSIV resolution.
 */

//#define __TRACE

#include <arch/interrupts.h>
#include <debug.h>
#include <heap.h>
#include <limits.h>
#include <os/types/interrupt_controller.h>
#include <string.h>

#include "internal.h"

// The INTERRUPT_ACPICONFORM_* flags an identity of the GSIV kind may carry,
// and the ones it must carry: every ACPI interrupt descriptor describes a
// line that exists (PRESENT) and that firmware fixed to the device (FIXED).
// ArchInterruptResolveGsiv refuses the ones that the architecture can't use.
#define __ACPICONFORM_KNOWN (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE | \
    INTERRUPT_ACPICONFORM_POLARITY | INTERRUPT_ACPICONFORM_SHAREABLE | INTERRUPT_ACPICONFORM_FIXED | \
    INTERRUPT_ACPICONFORM_ISA_IRQ)
#define __ACPICONFORM_REQUIRED (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED)

Spinlock_t                   g_controllerLock = OS_SPINLOCK_INIT;
SystemInterruptController_t* g_interruptControllers = NULL;

void
__AppendInterruptController(
    _In_ SystemInterruptController_t* controller)
{
    SystemInterruptController_t** link;

    for (link = &g_interruptControllers; *link != NULL; link = &(*link)->Link) { }
    *link = controller;
}

// Checks the operations of a new line controller against the rules of
// InterruptLineOperations.
static oserr_t
__ValidateLineOperations(
    _In_ uuid_t                                id,
    _In_ const struct InterruptLineOperations* operations)
{
    int oneShotCount;

    if (operations == NULL || operations->SetEnabled == NULL) {
        WARNING("InterruptControllerCreate: controller %u has no SetEnabled operation", id);
        return OS_EINVALPARAMS;
    }

    oneShotCount = (operations->CheckOneShot != NULL) + (operations->Mask != NULL) + (operations->Unmask != NULL);
    if (oneShotCount != 0 && oneShotCount != 3) {
        WARNING("InterruptControllerCreate: controller %u has only %d of the 3 one-shot operations", id, oneShotCount);
        return OS_EINVALPARAMS;
    }

    // Firmware names a line of such a controller by the ID of the controller,
    // and Device Tree line identities with controller zero are refused.
    if (operations->Resolve != NULL && id == UUID_INVALID) {
        WARNING("InterruptControllerCreate: a controller with a Resolve operation can't have ID 0");
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Tells whether firmware counts the lines of a line controller from 0 instead of
// by their system line. InterruptLineOperations describes the rule.
static int
__HasOwnLineNumbers(
    _In_ const SystemInterruptController_t* controller)
{
    return controller->Line.Operations.Resolve != NULL;
}

// Checks a new controller against every other line controller. A controller with
// line numbers of its own is searched by its ID (__FindOwnLineNumbersController),
// so no other controller may have that ID. The others are only found by a system
// line and may share an ID, as firmware can repeat the ID of an I/O APIC. No two
// controllers may own the same system line. Returns OS_EEXISTS or OS_EBUSY and
// copies the ID and the first line of the controller in the way. Must be called
// with g_controllerLock held.
static oserr_t
__CheckLineConflicts(
    _In_  const SystemInterruptController_t* newController,
    _Out_ uuid_t*                            conflictIdOut,
    _Out_ int*                               conflictLineOut)
{
    SystemInterruptController_t* controller;
    int                          newFirst = newController->Line.InterruptLineBase;
    int                          newLast = newFirst + (newController->Line.NumberOfInterruptLines - 1);
    int                          first;
    int                          last;
    oserr_t                      status;

    for (controller = g_interruptControllers; controller != NULL; controller = controller->Link) {
        if (controller->Type != SystemInterruptControllerLine) {
            continue;
        }

        // Every range is checked before its controller is created, so the last
        // line fits in an int. The line after it may not.
        first = controller->Line.InterruptLineBase;
        last = first + (controller->Line.NumberOfInterruptLines - 1);
        status = OS_EOK;
        if (controller->Id == newController->Id &&
            (__HasOwnLineNumbers(controller) || __HasOwnLineNumbers(newController))) {
            status = OS_EEXISTS;
        } else if (first <= newLast && newFirst <= last) {
            status = OS_EBUSY;
        }

        if (status != OS_EOK) {
            *conflictIdOut = controller->Id;
            *conflictLineOut = first;
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
InterruptControllerCreate(
    _In_     uuid_t                                id,
    _In_     int                                   interruptLineBase,
    _In_     int                                   numberOfInterrupts,
    _In_     const struct InterruptLineOperations* operations,
    _In_Opt_ void*                                 context)
{
    SystemInterruptController_t* controller;
    uuid_t                       conflictId = UUID_INVALID;
    int                          conflictLine = INTERRUPT_NONE;
    int                          lastLine;
    oserr_t                      status;

    TRACE("InterruptControllerCreate(id=%u, line=%d, count=%d)",
          id, interruptLineBase, numberOfInterrupts);
    if (__ControllerInInterruptContext()) {
        WARNING("InterruptControllerCreate: controller %u is created in interrupt context", id);
        return OS_EINVALPARAMS;
    }

    if (interruptLineBase < 0 || numberOfInterrupts <= 0 ||
        numberOfInterrupts - 1 > INT_MAX - interruptLineBase) {
        WARNING("InterruptControllerCreate: controller %u has invalid line range %d, count %d",
                id, interruptLineBase, numberOfInterrupts);
        return OS_EINVALPARAMS;
    }
    lastLine = interruptLineBase + (numberOfInterrupts - 1);

    status = __ValidateLineOperations(id, operations);
    if (status != OS_EOK) {
        return status;
    }

    controller = kmalloc(sizeof(*controller));
    if (controller == NULL) {
        ERROR("InterruptControllerCreate: allocation failed for controller %u", id);
        return OS_EOOM;
    }
    memset(controller, 0, sizeof(*controller));
    controller->Id = id;
    controller->Type = SystemInterruptControllerLine;
    controller->Line.InterruptLineBase = interruptLineBase;
    controller->Line.NumberOfInterruptLines = numberOfInterrupts;
    controller->Line.Operations = *operations;
    controller->Line.Context = context;

    SpinlockAcquireIrq(&g_controllerLock);
    status = __CheckLineConflicts(controller, &conflictId, &conflictLine);
    if (status == OS_EOK) {
        __AppendInterruptController(controller);
    }
    SpinlockReleaseIrq(&g_controllerLock);

    if (status != OS_EOK) {
        if (status == OS_EEXISTS) {
            WARNING("InterruptControllerCreate: controller %u exists already, its first line is %d",
                    id, conflictLine);
        } else {
            WARNING("InterruptControllerCreate: lines %d to %d of controller %u overlap controller %u, "
                    "whose first line is %d",
                    interruptLineBase, lastLine, id, conflictId, conflictLine);
        }
        kfree(controller);
        return status;
    }
    TRACE("InterruptControllerCreate: controller %u owns lines %d to %d",
          id, interruptLineBase, lastLine);
    return OS_EOK;
}

SystemInterruptController_t*
InterruptControllerLookupByLine(
    _In_ int interruptLine)
{
    SystemInterruptController_t* controller;

    if (interruptLine < 0) {
        return NULL;
    }

    SpinlockAcquireIrq(&g_controllerLock);
    for (controller = g_interruptControllers; controller != NULL; controller = controller->Link) {

        // Only line controllers can own a system interrupt line.
        if (controller->Type != SystemInterruptControllerLine) {
            continue;
        }

        // Subtract only after the lower-bound check to avoid overflowing the
        // exclusive upper bound when the last supported line is INT_MAX.
        if (interruptLine >= controller->Line.InterruptLineBase &&
            (interruptLine - controller->Line.InterruptLineBase) < controller->Line.NumberOfInterruptLines) {
            break;
        }
    }
    SpinlockReleaseIrq(&g_controllerLock);
    return controller;
}

// Finds a controller with line numbers of its own by its ID. No other line
// controller has the same ID (__CheckLineConflicts).
static SystemInterruptController_t*
__FindOwnLineNumbersController(
    _In_ uuid_t id)
{
    SystemInterruptController_t* controller;

    SpinlockAcquireIrq(&g_controllerLock);
    for (controller = g_interruptControllers; controller != NULL; controller = controller->Link) {
        if (controller->Type == SystemInterruptControllerLine && controller->Id == id &&
            __HasOwnLineNumbers(controller)) {
            break;
        }
    }
    SpinlockReleaseIrq(&g_controllerLock);
    return controller;
}

// Checks a system line against the line controller the caller named. The
// architecture decides which lines can be fixed device sources.
static oserr_t
__ValidateSystemLine(
    _In_ uuid_t controllerId,
    _In_ int    line)
{
    SystemInterruptController_t* controller;
    oserr_t                      status;

    // Repeat the architecture check at allocation: callers can submit a
    // resolved line directly, and a controller's registered range can include
    // CPU-local lines.
    status = ArchInterruptValidateFixedLine(line);
    if (status != OS_EOK) {
        WARNING("InterruptLineSourceValidate: line %d cannot be a fixed device line: %u", line, status);
        return status;
    }

    // Allocation already has a kernel identity. Do not reinterpret it as a
    // firmware identity or silently substitute another controller for this
    // line. A line of a controller with line numbers of its own is never named
    // by its system line.
    controller = InterruptControllerLookupByLine(line);
    if (controller == NULL || controller->Id != controllerId || __HasOwnLineNumbers(controller)) {
        TRACE("InterruptLineSourceValidate: controller %u does not take system line %d", controllerId, line);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Turns a line of a controller with line numbers of its own, counted from 0,
// into its system line. The architecture check (ArchInterruptValidateFixedLine)
// does not apply. It knows the lines of the architecture's own controller, such
// as the GIC, and this controller has a range of lines of its own.
static oserr_t
__ValidateControllerLine(
    _In_  const SystemInterruptController_t* controller,
    _In_  int                                line,
    _Out_ int*                               systemLineOut)
{
    if (line < 0 || line >= controller->Line.NumberOfInterruptLines) {
        WARNING("InterruptLineSourceValidate: controller %u has no line %d, it has %d lines",
                controller->Id, line, controller->Line.NumberOfInterruptLines);
        return OS_EINVALPARAMS;
    }
    *systemLineOut = controller->Line.InterruptLineBase + line;
    return OS_EOK;
}

oserr_t
InterruptLineSourceValidate(
    _In_  uuid_t controllerId,
    _In_  int    line,
    _Out_ int*   systemLineOut)
{
    SystemInterruptController_t* controller;
    oserr_t                      status;

    // Controllers live until shutdown, so the controller can be read after the
    // lookup has dropped the component lock.
    controller = __FindOwnLineNumbersController(controllerId);
    if (controller != NULL) {
        return __ValidateControllerLine(controller, line, systemLineOut);
    }

    status = __ValidateSystemLine(controllerId, line);
    if (status != OS_EOK) {
        return status;
    }
    *systemLineOut = line;
    return OS_EOK;
}

// Resolves the GSIV kind: the architecture hook turns the GSIV into a line,
// then the controller that owns the line is the answer. Only the hook knows
// which line a GSIV is and which flags the line will have
// (docs/acpi-device-bus-design.md, D18).
static oserr_t
__ResolveGsiv(
    _In_  const InterruptLineSourceIdentity_t* query,
    _Out_ uuid_t*                              idOut,
    _Out_ unsigned int*                        acpiConformOut)
{
    SystemInterruptController_t* controller;
    unsigned int                 acpiConform;
    int                          line;
    oserr_t                      status;

    // A GSIV line is always a fixed line from firmware. Unknown bits would
    // mean something this kernel does not know about.
    if ((query->AcpiConform & ~__ACPICONFORM_KNOWN) != 0 ||
        (query->AcpiConform & __ACPICONFORM_REQUIRED) != __ACPICONFORM_REQUIRED) {
        WARNING("InterruptLineSourceResolve: GSIV %u has invalid flags 0x%x", query->Line, query->AcpiConform);
        return OS_EINVALPARAMS;
    }

    status = ArchInterruptResolveGsiv(query->Line, query->AcpiConform, &line, &acpiConform);
    if (status != OS_EOK) {
        WARNING("InterruptLineSourceResolve: GSIV %u with flags 0x%x is refused: %u",
                query->Line, query->AcpiConform, status);
        return status;
    }

    controller = InterruptControllerLookupByLine(line);
    if (controller == NULL) {
        TRACE("InterruptLineSourceResolve: no controller owns line %d of GSIV %u", line, query->Line);
        return OS_ENOTSUPPORTED;
    }

    // A GSIV is a system line, so a controller with line numbers of its own
    // can't have it.
    status = __ValidateSystemLine(controller->Id, line);
    if (status != OS_EOK) {
        return status;
    }

    // Both answers are written only here, so a refused GSIV changes neither.
    *idOut = controller->Id;
    *acpiConformOut = acpiConform;
    TRACE("InterruptLineSourceResolve: GSIV %u is line %d of controller %u, flags 0x%x",
          query->Line, line, *idOut, *acpiConformOut);
    return OS_EOK;
}

oserr_t
InterruptLineSourceResolve(
    _In_  const InterruptLineSourceIdentity_t* query,
    _Out_ uuid_t*                              idOut,
    _Out_ unsigned int*                        acpiConformOut)
{
    int     systemLine;
    oserr_t status;

    if (query == NULL || idOut == NULL || acpiConformOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // Version 1 only knows the Device Tree kind, and its Kind field was
    // reserved, so it must stay zero.
    if ((query->Version != 1 && query->Version != 2) ||
        (query->Version == 1 && query->Kind != InterruptLineSourceDeviceTree)) {
        WARNING("InterruptLineSourceResolve: invalid identity version %u, kind %u", query->Version, query->Kind);
        return OS_EINVALPARAMS;
    }

    if (query->Kind == InterruptLineSourceGsiv) {
        return __ResolveGsiv(query, idOut, acpiConformOut);
    }

    if (query->Kind != InterruptLineSourceDeviceTree || query->FirmwareController == 0) {
        WARNING("InterruptLineSourceResolve: invalid identity kind %u, controller %u", query->Kind, query->FirmwareController);
        return OS_EINVALPARAMS;
    }

    // Line controllers are registered with their firmware identity as kernel ID
    // (for example a device tree phandle), so the firmware controller is also
    // the kernel controller. Keep that translation here, allocation only sees
    // kernel IDs. A line above INT_MAX becomes negative, which both checks of
    // InterruptLineSourceValidate refuse. The system line is only checked here.
    // The caller names the line again when it reserves it, and the reservation
    // translates it once more.
    status = InterruptLineSourceValidate(query->FirmwareController, (int)query->Line, &systemLine);
    if (status != OS_EOK) {
        return status;
    }

    // This kind has no flags. FirmwareController uses their place in the identity.
    *idOut = query->FirmwareController;
    *acpiConformOut = 0;
    TRACE("InterruptLineSourceResolve: controller %u, line %u, system line %d", *idOut, query->Line, systemLine);
    return OS_EOK;
}
