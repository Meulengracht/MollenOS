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
 * System Component Infrastructure 
 * - The Interrupt Controller component. This component has the task
 *   of mapping and managing interrupt controllers
 */

//#define __TRACE

#include <os/types/interrupt_controller.h>
#include <assert.h>
#include <arch/interrupts.h>
#include <arch/utils.h>
#include <component/ic.h>
#include <debug.h>
#include <heap.h>
#include <interrupts/interrupts.h>
#include <limits.h>
#include <machine.h>
#include <spinlock.h>
#include <string.h>

// The INTERRUPT_ACPICONFORM_* flags an identity of the GSIV kind may carry,
// and the ones it must carry: every ACPI interrupt descriptor describes a
// line that exists (PRESENT) and that firmware fixed to the device (FIXED).
#define __ACPICONFORM_KNOWN (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE | \
    INTERRUPT_ACPICONFORM_POLARITY | INTERRUPT_ACPICONFORM_SHAREABLE | INTERRUPT_ACPICONFORM_FIXED)
#define __ACPICONFORM_REQUIRED (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED)

static Spinlock_t   g_controllerLock = OS_SPINLOCK_INIT;
static uuid_t       g_messageControllerIdGen;

// Kernel handlers are registered during platform startup, before message
// controllers are created. Legacy PIC lines still need a permanent route when
// there is no IOAPIC controller.
static SystemInterruptController_t g_localController = {
    .Type = SystemInterruptControllerLocal
};
static SystemInterruptController_t g_platformLineController = {
    .Type = SystemInterruptControllerLine
};

static uint32_t
__PlatformMessageCapacity(
    _In_ void* context)
{
    (void)context;
    return InterruptMessageVectorCount();
}

static oserr_t
__PlatformMessageReserve(
    _In_    void*                          context,
    _In_    uint32_t                       ordinal,
    _InOut_ InterruptControllerResource_t* resource)
{
    InterruptDescriptor_t descriptor = { 0 };
    oserr_t               status;

    (void)context;
    status = InterruptMessageVector(ordinal, &descriptor, &resource->Message);
    if (status != OS_EOK) {
        ERROR("__PlatformMessageReserve: InterruptMessageVector ordinal %u failed: %u",
              ordinal, status);
        return status;
    }
    resource->TableIndex = (uuid_t)descriptor.Line;
    resource->Line = descriptor.Line;
    return OS_EOK;
}

static oserr_t
__PlatformMessageSetEnabled(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    oserr_t status;

    (void)context;
    status = InterruptConfigure(resource, enable);
    if (status != OS_EOK) {
        ERROR("__PlatformMessageSetEnabled: InterruptConfigure index %u, enable %d failed: %u",
              resource->TableIndex, enable, status);
    }
    return status;
}

static oserr_t
__PlatformMessageRelease(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  retire)
{
    // The platform has no separately allocated remapping resources. Its vector
    // claim, including permanent retirement, belongs to the common core.
    (void)context;
    (void)resource;
    (void)retire;
    return OS_EOK;
}

oserr_t
SystemInterruptsInitialize(void)
{
    const InterruptMessageControllerIdentity_t source = {
        .Version = 1,
        .Kind = InterruptMessageControllerKindPlatform
    };
    
    const struct InterruptMessageBackend backend = {
        .Operations = {
            .Capacity = __PlatformMessageCapacity,
            .AllocateOrdinal = __PlatformMessageReserve,
            .SetEnabled = __PlatformMessageSetEnabled,
            .Release = __PlatformMessageRelease
        }
    };

    oserr_t oserr;
    uuid_t  controllerId;

    TRACE("SystemInterruptsInitialize()");

    // Initialize the interrupt components of the system. The interrupt table
    // comes first, as InitializeInterruptHandlers reserves interrupts in it.
    oserr = InitializeInterruptTable();
    if (oserr != OS_EOK) {
        ERROR("SystemInterruptsInitialize: InitializeInterruptTable failed: %u", oserr);
        ArchProcessorHalt();
    }
    InitializeInterruptHandlers();
    
    // Allow the architecture to initialize platform-specific interrupts
    oserr = PlatformInterruptInitialize();
    if (oserr != OS_EOK) {
        ERROR("SystemInterruptsInitialize: PlatformInterruptInitialize failed: %u", oserr);
        ArchProcessorHalt();
    }

    // If there are no interrupt message vectors, no further initialization is needed.
    if (InterruptMessageVectorCount() == 0) {
        TRACE("SystemInterruptsInitialize: no platform message vectors");
        return OS_EOK;
    }

    oserr = CreateInterruptMessageController(&source, &backend, &controllerId);
    if (oserr != OS_EOK) {
        ERROR("SystemInterruptsInitialize: CreateInterruptMessageController failed: %u", oserr);
        return oserr;
    }
    TRACE("SystemInterruptsInitialize: platform message controller %u", controllerId);
    return OS_EOK;
}

static void
__AppendInterruptController(
    _In_ SystemInterruptController_t* controller)
{
    SystemInterruptController_t** link;

    // iterate to end of list
    for (link = &GetMachine()->InterruptController; *link != NULL; link = &(*link)->Link) { }

    // append it
    *link = controller;
}

// Copies the first system line and the line count of a controller. Returns 0
// for message and local controllers, which own no lines.
static int
__GetLineRange(
    _In_  const SystemInterruptController_t* controller,
    _Out_ int*                               firstLineOut,
    _Out_ int*                               lineCountOut)
{
    if (controller->Type == SystemInterruptControllerLine) {
        *firstLineOut = controller->Line.InterruptLineBase;
        *lineCountOut = controller->Line.NumberOfInterruptLines;
        return 1;
    }
    if (controller->Type == SystemInterruptControllerCascade) {
        *firstLineOut = controller->Cascade.InterruptLineBase;
        *lineCountOut = controller->Cascade.NumberOfInterruptLines;
        return 1;
    }
    return 0;
}

oserr_t
CreateInterruptController(
    _In_ uuid_t    id,
    _In_ int       interruptLineBase,
    _In_ int       numberOfInterrupts,
    _In_ uintptr_t baseAddress)
{
    SystemInterruptController_t* controller;

    TRACE("CreateInterruptController(id=%u, line=%d, count=%d, address=0x%" PRIxIN ")",
          id, interruptLineBase, numberOfInterrupts, baseAddress);
    if (interruptLineBase < 0 || numberOfInterrupts <= 0) {
        WARNING("CreateInterruptController: invalid line range %d, count %d",
                interruptLineBase, numberOfInterrupts);
        return OS_EINVALPARAMS;
    }
    if (numberOfInterrupts - 1 > INT_MAX - interruptLineBase) {
        WARNING("CreateInterruptController: line range overflows at %d, count %d",
                interruptLineBase, numberOfInterrupts);
        return OS_EINVALPARAMS;
    }

    controller = kmalloc(sizeof(*controller));
    if (controller == NULL) {
        ERROR("CreateInterruptController: allocation failed for controller %u", id);
        return OS_EOOM;
    }
    memset(controller, 0, sizeof(*controller));
    controller->Id = id;
    controller->Type = SystemInterruptControllerLine;
    controller->Line.InterruptLineBase = interruptLineBase;
    controller->Line.NumberOfInterruptLines = numberOfInterrupts;
    controller->Line.MemoryAddress = baseAddress;

    SpinlockAcquireIrq(&g_controllerLock);
    __AppendInterruptController(controller);
    SpinlockReleaseIrq(&g_controllerLock);
    return OS_EOK;
}

// Checks a new cascade controller against every controller that owns lines.
// A Device Tree line identity finds a cascade controller by its ID, so no
// other line or cascade controller may have it. No two controllers may own
// the same system line. Returns OS_EEXISTS or OS_EBUSY and copies the ID of
// the controller in the way to conflictOut. Must be called with
// g_controllerLock held.
static oserr_t
__CheckCascadeConflicts(
    _In_  const SystemInterruptController_t* cascade,
    _Out_ uuid_t*                            conflictOut)
{
    SystemInterruptController_t* controller;
    int                          cascadeFirst = cascade->Cascade.InterruptLineBase;
    int                          cascadeLast = cascadeFirst + cascade->Cascade.NumberOfInterruptLines - 1;
    int                          first;
    int                          count;

    for (controller = GetMachine()->InterruptController; controller != NULL; controller = controller->Link) {
        if (!__GetLineRange(controller, &first, &count)) {
            continue;
        }

        if (controller->Id == cascade->Id) {
            *conflictOut = controller->Id;
            return OS_EEXISTS;
        }

        // Both ranges were checked when they were created, so their last
        // lines fit in an int.
        if (first <= cascadeLast && cascadeFirst <= first + count - 1) {
            *conflictOut = controller->Id;
            return OS_EBUSY;
        }
    }
    return OS_EOK;
}

oserr_t
CreateInterruptCascadeController(
    _In_ uuid_t                                   id,
    _In_ int                                      interruptLineBase,
    _In_ int                                      numberOfInterrupts,
    _In_ const struct InterruptCascadeOperations* operations,
    _In_ void*                                    context)
{
    SystemInterruptController_t* controller;
    uuid_t                       conflict = UUID_INVALID;
    oserr_t                      status;

    TRACE("CreateInterruptCascadeController(id=%u, line=%d, count=%d)",
          id, interruptLineBase, numberOfInterrupts);
    if (InterruptGetActiveStatus()) {
        WARNING("CreateInterruptCascadeController: controller %u is created in interrupt context", id);
        return OS_EINVALPARAMS;
    }

    // A device tree phandle is never zero, and Device Tree line identities
    // with controller zero are refused.
    if (id == UUID_INVALID) {
        WARNING("CreateInterruptCascadeController: controller ID 0 is invalid");
        return OS_EINVALPARAMS;
    }

    if (interruptLineBase < 0 || numberOfInterrupts <= 0 ||
        numberOfInterrupts - 1 > INT_MAX - interruptLineBase) {
        WARNING("CreateInterruptCascadeController: controller %u has invalid line range %d, count %d",
                id, interruptLineBase, numberOfInterrupts);
        return OS_EINVALPARAMS;
    }

    if (operations == NULL || operations->Resolve == NULL ||
        operations->SetEnabled == NULL || operations->Release == NULL) {
        WARNING("CreateInterruptCascadeController: controller %u is missing an operation", id);
        return OS_EINVALPARAMS;
    }

    controller = kmalloc(sizeof(*controller));
    if (controller == NULL) {
        ERROR("CreateInterruptCascadeController: allocation failed for controller %u", id);
        return OS_EOOM;
    }
    memset(controller, 0, sizeof(*controller));
    controller->Id = id;
    controller->Type = SystemInterruptControllerCascade;
    controller->Cascade.InterruptLineBase = interruptLineBase;
    controller->Cascade.NumberOfInterruptLines = numberOfInterrupts;
    controller->Cascade.Operations = *operations;
    controller->Cascade.Context = context;

    SpinlockAcquireIrq(&g_controllerLock);
    status = __CheckCascadeConflicts(controller, &conflict);
    if (status == OS_EOK) {
        __AppendInterruptController(controller);
    }
    SpinlockReleaseIrq(&g_controllerLock);

    if (status != OS_EOK) {
        if (status == OS_EEXISTS) {
            WARNING("CreateInterruptCascadeController: controller %u exists already", id);
        } else {
            WARNING("CreateInterruptCascadeController: lines %d to %d of controller %u are owned by controller %u",
                    interruptLineBase, interruptLineBase + numberOfInterrupts - 1, id, conflict);
        }
        kfree(controller);
        return status;
    }
    TRACE("CreateInterruptCascadeController: controller %u owns lines %d to %d",
          id, interruptLineBase, interruptLineBase + numberOfInterrupts - 1);
    return OS_EOK;
}

SystemInterruptController_t*
GetNextInterruptController(
    _In_ SystemInterruptController_t* previous)
{
    SystemInterruptController_t* controller;

    SpinlockAcquireIrq(&g_controllerLock);
    controller = previous == NULL ? GetMachine()->InterruptController : previous->Link;
    SpinlockReleaseIrq(&g_controllerLock);
    return controller;
}

oserr_t
CreateInterruptOverrides(
    _In_ int NumberOfInterruptOverrides)
{
    int i;

    TRACE("CreateInterruptOverrides(count=%d)", NumberOfInterruptOverrides);
    assert(GetMachine()->Overrides == NULL);
    assert(NumberOfInterruptOverrides > 0);

    // Allocate the number of interrupts
    GetMachine()->NumberOfOverrides = NumberOfInterruptOverrides;
    GetMachine()->Overrides         = (SystemInterruptOverride_t*)kmalloc(
        sizeof(SystemInterruptOverride_t) * NumberOfInterruptOverrides);
    if (GetMachine()->Overrides == NULL) {
        ERROR("CreateInterruptOverrides: allocation failed for %d entries", NumberOfInterruptOverrides);
        return OS_EOOM;
    }

    // Set them unused
    for (i = 0; i < NumberOfInterruptOverrides; i++) {
        GetMachine()->Overrides[i].SourceLine = -1;
    }
    return OS_EOK;
}

oserr_t
RegisterInterruptOverride(
    _In_ int          SourceInterruptLine,
    _In_ int          DestinationInterruptLine,
    _In_ unsigned int InterruptFlags)
{
#ifdef __OSCONFIG_ACPI_SUPPORT
    int i;

    TRACE("RegisterInterruptOverride(source=%d, destination=%d, flags=0x%x)",
          SourceInterruptLine, DestinationInterruptLine, InterruptFlags);
    assert(GetMachine()->NumberOfOverrides > 0);

    // Find an unused entry and store it there
    for (i = 0; i < GetMachine()->NumberOfOverrides; i++) {
        if (GetMachine()->Overrides[i].SourceLine == -1) {
            GetMachine()->Overrides[i].SourceLine       = SourceInterruptLine;
            GetMachine()->Overrides[i].DestinationLine  = DestinationInterruptLine;
            GetMachine()->Overrides[i].OverrideFlags    = ConvertAcpiFlagsToConformFlags(InterruptFlags, DestinationInterruptLine);
            return OS_EOK;
        }
    }
    ERROR("RegisterInterruptOverride: no free entry for source %d, destination %d",
          SourceInterruptLine, DestinationInterruptLine);
    return OS_EUNKNOWN;
#else
    TRACE("RegisterInterruptOverride: ACPI overrides are not supported");
    (void)SourceInterruptLine;
    (void)DestinationInterruptLine;
    (void)InterruptFlags;
    return OS_ENOTSUPPORTED;
#endif
}

int
GetPinOffsetByLine(
    _In_ int interruptLine)
{
    SystemInterruptController_t* controller;
    int                          first;
    int                          count;

    controller = GetInterruptControllerByLine(interruptLine);
    if (controller == NULL || !__GetLineRange(controller, &first, &count)) {
        return INTERRUPT_NONE;
    }
    return interruptLine - first;
}

SystemInterruptController_t*
GetInterruptControllerByLine(
    _In_ int interruptLine)
{
    SystemInterruptController_t* controller;
    int                          first;
    int                          count;

    if (interruptLine < 0) {
        return NULL;
    }

    SpinlockAcquireIrq(&g_controllerLock);
    for (controller = GetMachine()->InterruptController; controller != NULL; controller = controller->Link) {

        // Only line and cascade controllers can own a system interrupt line.
        if (!__GetLineRange(controller, &first, &count)) {
            continue;
        }

        // Subtract only after the lower-bound check to avoid overflowing the
        // exclusive upper bound when the last supported line is INT_MAX.
        if (interruptLine >= first && (interruptLine - first) < count) {
            break;
        }
    }
    SpinlockReleaseIrq(&g_controllerLock);
    return controller;
}

static int
__ValidControllerQuery(
    _In_ const InterruptMessageControllerIdentity_t* query)
{
    if (query == NULL || query->Version != 1) {
        return 0;
    }

    // A PCI function is named by a 16-bit segment and a 16-bit requester ID.
    if (query->Kind == InterruptMessageControllerKindPciFunction) {
        return query->FirmwareNode <= UINT16_MAX && query->RequesterId <= UINT16_MAX;
    }

    // Every other kind names a whole controller, never one function.
    if (query->RequesterId != 0) {
        return 0;
    }

    if (query->Kind == InterruptMessageControllerKindPlatform) {
        return query->FirmwareNode == 0;
    }
    
    return query->Kind == InterruptMessageControllerKindDeviceTree;
}

static SystemInterruptController_t*
__FindMessageController(
    _In_ const InterruptMessageControllerIdentity_t* identity)
{
    SystemInterruptController_t* controller;

    for (controller = GetMachine()->InterruptController; controller != NULL; controller = controller->Link) {
        if (controller->Type != SystemInterruptControllerMessage) {
            continue;
        }
        if (controller->Message.Source.Kind == identity->Kind &&
            controller->Message.Source.FirmwareNode == identity->FirmwareNode &&
            controller->Message.Source.RequesterId == identity->RequesterId) {
            return controller;
        }
    }
    return NULL;
}

static oserr_t
__ValidateInterruptMessageBackend(
    _In_ const struct InterruptMessageBackend* backend)
{
    if (backend == NULL) {
        WARNING("__ValidateInterruptMessageBackend: missing backend");
        return OS_EINVALPARAMS;
    }

    if (backend->Operations.Capacity == NULL || backend->Operations.AllocateOrdinal == NULL) {
        WARNING("__ValidateInterruptMessageBackend: missing Capacity or AllocateOrdinal callback");
        return OS_EINVALPARAMS;
    }

    if (backend->Operations.SetEnabled == NULL || backend->Operations.Release == NULL) {
        WARNING("__ValidateInterruptMessageBackend: missing SetEnabled or Release callback");
        return OS_EINVALPARAMS;
    }

    // The group code frees the table slot of a released message only for
    // Dropped. Refuse any other value, so a wrong one is found when the
    // controller is created and not when a late write reaches another handler.
    if (backend->LateWrites != InterruptMessageLateWritesArrive &&
        backend->LateWrites != InterruptMessageLateWritesDropped) {
        WARNING("__ValidateInterruptMessageBackend: unknown LateWrites value %u",
                (unsigned int)backend->LateWrites);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
CreateInterruptMessageController(
    _In_  const InterruptMessageControllerIdentity_t* identity,
    _In_  const struct InterruptMessageBackend*       backend,
    _Out_ uuid_t*                                     idOut)
{
    SystemInterruptController_t* controller;
    oserr_t                      status = OS_EOK;

    TRACE("CreateInterruptMessageController(identity=%p, backend=%p)", identity, backend);
    if (InterruptGetActiveStatus() || idOut == NULL) {
        WARNING("CreateInterruptMessageController: interrupt context or missing output");
        return OS_EINVALPARAMS;
    }
    
    status = __ValidateInterruptMessageBackend(backend);
    if (status != OS_EOK) {
        return status;
    }

    if (!__ValidControllerQuery(identity)) {
        WARNING("CreateInterruptMessageController: invalid identity");
        return OS_EINVALPARAMS;
    }
    
    controller = kmalloc(sizeof(SystemInterruptController_t));
    if (controller == NULL) {
        ERROR("CreateInterruptMessageController: allocation failed for kind %u, node %u, requester %x",
              identity->Kind, identity->FirmwareNode, identity->RequesterId);
        return OS_EOOM;
    }

    memset(controller, 0, sizeof(SystemInterruptController_t));
    controller->Type = SystemInterruptControllerMessage;
    controller->Message.Source = *identity;
    controller->Message.Backend = *backend;

    SpinlockAcquireIrq(&g_controllerLock);
    if (__FindMessageController(identity) != NULL) {
        status = OS_EEXISTS;
    } else if (g_messageControllerIdGen == UINT32_MAX) {
        status = OS_EOVERFLOW;
    } else {
        controller->Id = ++g_messageControllerIdGen;
        __AppendInterruptController(controller);
        *idOut = controller->Id;
    }
    SpinlockReleaseIrq(&g_controllerLock);
    
    if (status != OS_EOK) {
        if (status == OS_EEXISTS) {
            WARNING("CreateInterruptMessageController: duplicate kind %u, node %u, requester %x",
                    identity->Kind, identity->FirmwareNode, identity->RequesterId);
        } else {
            ERROR("CreateInterruptMessageController: controller IDs exhausted");
        }
        kfree(controller);
        return status;
    }
    TRACE("CreateInterruptMessageController: controller %u, kind %u, node %u, requester %x",
          controller->Id, identity->Kind, identity->FirmwareNode, identity->RequesterId);
    return OS_EOK;
}

// Copies the ID of the message controller with the identity to idOut.
// Returns 0 and leaves idOut unchanged when no controller has it.
static int
__CopyMessageControllerId(
    _In_  const InterruptMessageControllerIdentity_t* identity,
    _Out_ uuid_t*                                     idOut)
{
    SystemInterruptController_t* controller;

    SpinlockAcquireIrq(&g_controllerLock);
    controller = __FindMessageController(identity);
    if (controller != NULL) {
        *idOut = controller->Id;
    }
    SpinlockReleaseIrq(&g_controllerLock);
    return controller != NULL;
}

// Asks the architecture to create the controller of a PCI function that has
// none yet. Called without g_controllerLock held, because the hook allocates
// and takes a mutex.
// Two callers can ask for the same function at the same time. The hook
// answers OS_EEXISTS to the one that comes second, and that caller then gets
// the ID of the controller the first one created. OS_EEXISTS while no
// controller has the identity means that the function's messages would carry
// the hardware ID of another function, which has a controller already. The
// function then gets no controller of its own, so the answer is
// OS_ENOTSUPPORTED.
static oserr_t
__CreatePciFunctionController(
    _In_  const InterruptMessageControllerIdentity_t* query,
    _Out_ uuid_t*                                     idOut)
{
    oserr_t status;

    status = ArchInterruptCreatePciMessageController(
        query->FirmwareNode,
        (uint16_t)query->RequesterId,
        idOut
    );
    if (status == OS_EOK) {
        TRACE("__CreatePciFunctionController: controller %u for PCI function %u:%04x",
              *idOut, query->FirmwareNode, query->RequesterId);
        return OS_EOK;
    }

    if (status == OS_ENOTSUPPORTED) {
        TRACE("__CreatePciFunctionController: no controller for PCI function %u:%04x",
              query->FirmwareNode, query->RequesterId);
        return OS_ENOTSUPPORTED;
    }

    if (status != OS_EEXISTS) {
        ERROR("__CreatePciFunctionController: ArchInterruptCreatePciMessageController %u:%04x failed: %u",
              query->FirmwareNode, query->RequesterId, status);
        return status;
    }

    if (!__CopyMessageControllerId(query, idOut)) {
        WARNING("__CreatePciFunctionController: PCI function %u:%04x shares its message hardware ID "
                "with another function, it gets no controller",
                query->FirmwareNode, query->RequesterId);
        return OS_ENOTSUPPORTED;
    }
    TRACE("__CreatePciFunctionController: controller %u for PCI function %u:%04x was created by another caller",
          *idOut, query->FirmwareNode, query->RequesterId);
    return OS_EOK;
}

oserr_t
InterruptMessageControllerResolve(
    _In_  const InterruptMessageControllerIdentity_t* query,
    _Out_ uuid_t*                                     idOut)
{
    TRACE("InterruptMessageControllerResolve(query=%p)", query);
    if (!__ValidControllerQuery(query) || idOut == NULL) {
        WARNING("InterruptMessageControllerResolve: invalid query or missing output");
        return OS_EINVALPARAMS;
    }

    if (__CopyMessageControllerId(query, idOut)) {
        TRACE("InterruptMessageControllerResolve: controller %u", *idOut);
        return OS_EOK;
    }

    // Controllers of PCI functions are created on the first resolve, by the
    // architecture. Every other controller is registered during platform
    // start, so an unknown identity has none.
    if (query->Kind == InterruptMessageControllerKindPciFunction) {
        return __CreatePciFunctionController(query, idOut);
    }

    TRACE("InterruptMessageControllerResolve: no controller for kind %u, node %u, requester %x",
          query->Kind, query->FirmwareNode, query->RequesterId);
    return OS_ENOTSUPPORTED;
}

static SystemInterruptController_t*
__FindCascadeController(
    _In_ uuid_t id)
{
    SystemInterruptController_t* controller;

    SpinlockAcquireIrq(&g_controllerLock);
    for (controller = GetMachine()->InterruptController; controller != NULL; controller = controller->Link) {
        if (controller->Type == SystemInterruptControllerCascade && controller->Id == id) {
            break;
        }
    }
    SpinlockReleaseIrq(&g_controllerLock);
    return controller;
}

// Checks a system line against the line controller the caller named. The
// architecture decides which lines can be fixed device sources.
static oserr_t
__ValidateLineControllerLine(
    _In_ uuid_t controllerId,
    _In_ int    line)
{
    SystemInterruptController_t* controller;
    oserr_t                      status;

    // Repeat the architecture check at allocation: callers can submit a
    // resolved line directly, and a controller's registered range can include
    // CPU-local lines.
    status = InterruptValidateFixedLine(line);
    if (status != OS_EOK) {
        WARNING("InterruptLineSourceValidate: line %d cannot be a fixed device line: %u", line, status);
        return status;
    }

    // Allocation already has a kernel identity. Do not reinterpret it as a
    // firmware identity or silently substitute another controller for this
    // line. A line of a cascade controller is never named by its system line.
    controller = GetInterruptControllerByLine(line);
    if (controller == NULL || controller->Type != SystemInterruptControllerLine || controller->Id != controllerId) {
        TRACE("InterruptLineSourceValidate: line controller %u does not own line %d", controllerId, line);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Turns a line of a cascade controller, counted from 0, into its system line.
// The architecture check (InterruptValidateFixedLine) does not apply. It
// knows the lines of the architecture's own controller, such as the GIC, and
// the cascade controller has a range of lines of its own.
static oserr_t
__ValidateCascadeLine(
    _In_  const SystemInterruptController_t* controller,
    _In_  int                                line,
    _Out_ int*                               systemLineOut)
{
    if (line < 0 || line >= controller->Cascade.NumberOfInterruptLines) {
        WARNING("InterruptLineSourceValidate: cascade controller %u has no line %d, it has %d lines",
                controller->Id, line, controller->Cascade.NumberOfInterruptLines);
        return OS_EINVALPARAMS;
    }
    *systemLineOut = controller->Cascade.InterruptLineBase + line;
    return OS_EOK;
}

oserr_t
InterruptLineSourceValidate(
    _In_  uuid_t controllerId,
    _In_  int    line,
    _Out_ int*   systemLineOut)
{
    SystemInterruptController_t* cascade;
    oserr_t                      status;

    // Controllers live until shutdown, so the cascade controller can be read
    // after the lookup has dropped the component lock.
    cascade = __FindCascadeController(controllerId);
    if (cascade != NULL) {
        return __ValidateCascadeLine(cascade, line, systemLineOut);
    }

    status = __ValidateLineControllerLine(controllerId, line);
    if (status != OS_EOK) {
        return status;
    }
    *systemLineOut = line;
    return OS_EOK;
}

// Resolves the GSIV kind: the architecture hook turns the GSIV into a line,
// then the controller that owns the line is the answer. The hook is the only
// place with architecture rules (docs/acpi-device-bus-design.md, D18).
static oserr_t
__ResolveGsiv(
    _In_  const InterruptLineSourceIdentity_t* query,
    _Out_ uuid_t*                              idOut)
{
    SystemInterruptController_t* controller;
    unsigned int                 acpiFlags;
    int                          line;
    oserr_t                      status;

    // A GSIV line is always a fixed line from firmware. Unknown bits would
    // mean something this kernel does not know about.
    if ((query->AcpiConform & ~__ACPICONFORM_KNOWN) != 0 ||
        (query->AcpiConform & __ACPICONFORM_REQUIRED) != __ACPICONFORM_REQUIRED) {
        WARNING("InterruptLineSourceResolve: GSIV %u has invalid flags 0x%x", query->Line, query->AcpiConform);
        return OS_EINVALPARAMS;
    }

    status = ArchInterruptResolveGsiv(query->Line, query->AcpiConform, &line, &acpiFlags);
    if (status != OS_EOK) {
        WARNING("InterruptLineSourceResolve: GSIV %u with flags 0x%x is refused: %u",
                query->Line, query->AcpiConform, status);
        return status;
    }

    controller = GetInterruptControllerByLine(line);
    if (controller == NULL) {
        TRACE("InterruptLineSourceResolve: no controller owns line %d of GSIV %u", line, query->Line);
        return OS_ENOTSUPPORTED;
    }

    // A GSIV is a system line, so only a line controller can own it.
    status = __ValidateLineControllerLine(controller->Id, line);
    if (status != OS_EOK) {
        return status;
    }

    *idOut = controller->Id;
    TRACE("InterruptLineSourceResolve: GSIV %u is line %d (flags 0x%x) of controller %u",
          query->Line, line, acpiFlags, *idOut);
    return OS_EOK;
}

oserr_t
InterruptLineSourceResolve(
    _In_  const InterruptLineSourceIdentity_t* query,
    _Out_ uuid_t*                              idOut)
{
    int     systemLine;
    oserr_t status;

    if (query == NULL || idOut == NULL) {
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
        return __ResolveGsiv(query, idOut);
    }

    if (query->Kind != InterruptLineSourceDeviceTree || query->FirmwareController == 0) {
        WARNING("InterruptLineSourceResolve: invalid identity kind %u, controller %u", query->Kind, query->FirmwareController);
        return OS_EINVALPARAMS;
    }

    // Line and cascade controllers are registered with their firmware identity
    // as kernel ID (for example a device tree phandle), so the firmware
    // controller is also the kernel controller. Keep that translation here,
    // allocation only sees kernel IDs. A line above INT_MAX becomes negative,
    // which the architecture check and the cascade check refuse. The system
    // line is only checked here. The caller names the line again when it
    // reserves it, and the reservation translates it once more.
    status = InterruptLineSourceValidate(query->FirmwareController, (int)query->Line, &systemLine);
    if (status != OS_EOK) {
        return status;
    }

    *idOut = query->FirmwareController;
    TRACE("InterruptLineSourceResolve: controller %u, line %u, system line %d", *idOut, query->Line, systemLine);
    return OS_EOK;
}

oserr_t
InterruptMessageControllerLookup(
    _In_  uuid_t                        controllerId,
    _In_  int                           kernelHandlers,
    _Out_ SystemInterruptController_t** controllerOut)
{
    const InterruptMessageControllerIdentity_t platform = {
        .Version = 1,
        .Kind = InterruptMessageControllerKindPlatform
    };
    SystemInterruptController_t* controller;
    oserr_t                      status;

    TRACE("InterruptMessageControllerLookup(id=%u, kernel=%d)", controllerId, kernelHandlers);
    if (controllerId == UUID_INVALID && kernelHandlers) {
        status = InterruptMessageControllerResolve(&platform, &controllerId);
        if (status != OS_EOK) {
            return status;
        }
    }
    
    if (controllerId == UUID_INVALID) {
        TRACE("InterruptMessageControllerLookup: no message controller selected");
        return OS_ENOTSUPPORTED;
    }

    SpinlockAcquireIrq(&g_controllerLock);
    for (controller = GetMachine()->InterruptController; controller != NULL; controller = controller->Link) {
        if (controller->Type == SystemInterruptControllerMessage && controller->Id == controllerId) {
            *controllerOut = controller;
            break;
        }
    }
    SpinlockReleaseIrq(&g_controllerLock);
    if (controller == NULL) {
        TRACE("InterruptMessageControllerLookup: controller %u not found", controllerId);
        return OS_ENOENT;
    }
    return OS_EOK;
}

uint32_t
InterruptMessageControllerCapacity(
    _In_ SystemInterruptController_t* controller)
{
    const struct InterruptMessageBackend* backend = &controller->Message.Backend;

    return backend->Operations.Capacity(backend->Context);
}

InterruptMessageLateWrites_t
InterruptMessageControllerLateWrites(
    _In_ SystemInterruptController_t* controller)
{
    return controller->Message.Backend.LateWrites;
}

oserr_t
InterruptControllerResolve(
    _InOut_ InterruptDescriptor_t*         descriptor,
    _In_    unsigned int                   flags,
    _Out_   InterruptControllerResource_t* resource)
{
    SystemInterruptController_t* cascade = NULL;
    SystemInterruptController_t* controller;
    int                          line;
    oserr_t                      status;

    TRACE("InterruptControllerResolve(line=%d, pin=%d, flags=0x%x)",
          descriptor->Line, descriptor->Pin, flags);
    memset(resource, 0, sizeof(*resource));

    // A cascade controller gives the table slots of its own lines. Software
    // interrupts and every other line get theirs from the architecture.
    // Messages never come here (InterruptControllerAllocateMessage).
    if (!(flags & INTERRUPT_SOFT)) {
        controller = GetInterruptControllerByLine(descriptor->Line);
        if (controller != NULL && controller->Type == SystemInterruptControllerCascade) {
            cascade = controller;
        }
    }

    if (cascade != NULL) {
        line = descriptor->Line - cascade->Cascade.InterruptLineBase;
        status = cascade->Cascade.Operations.Resolve(cascade->Cascade.Context, line, &resource->TableIndex);
        if (status != OS_EOK) {
            ERROR("InterruptControllerResolve: Resolve cascade controller %u, line %d failed: %u",
                  cascade->Id, line, status);
            return status;
        }
    } else {
        status = InterruptResolve(descriptor, flags, &resource->TableIndex);
        if (status != OS_EOK) {
            ERROR("InterruptControllerResolve: InterruptResolve line %d, flags 0x%x failed: %u",
                  descriptor->Line, flags, status);
            return status;
        }
    }

    resource->Flags = flags;
    resource->Line = descriptor->Line;
    resource->Source = descriptor->Line;
    resource->Pin = descriptor->Pin;
    resource->AcpiConform = descriptor->AcpiConform;
    if (flags & INTERRUPT_SOFT) {
        resource->Controller = &g_localController;
    } else if (cascade != NULL) {
        resource->Controller = cascade;
    } else {
        resource->Controller = GetInterruptControllerByLine(descriptor->Line);
        if (resource->Controller == NULL) {
            resource->Controller = &g_platformLineController;
        }
    }
    TRACE("InterruptControllerResolve: table index %u, controller type %u",
          resource->TableIndex, resource->Controller->Type);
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
    resource->Source = INTERRUPT_NONE;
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

// The line of a resource of a cascade controller, counted from the
// controller's first line.
static int
__CascadeLine(
    _In_ const InterruptControllerResource_t* resource)
{
    return resource->Line - resource->Controller->Cascade.InterruptLineBase;
}

static oserr_t
__SetCascadeLineEnabled(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    const SystemInterruptCascadeController_t* cascade = &resource->Controller->Cascade;
    oserr_t                                   status;

    status = cascade->Operations.SetEnabled(cascade->Context, __CascadeLine(resource), enable);
    if (status != OS_EOK) {
        ERROR("InterruptControllerSetEnabled: SetEnabled cascade controller %u, line %d, enable %d failed: %u",
              resource->Controller->Id, __CascadeLine(resource), enable, status);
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

    TRACE("InterruptControllerSetEnabled(type=%u, controller=%u, index=%u, enable=%d)",
          resource->Controller->Type, resource->Controller->Id, resource->TableIndex, enable);
    if (resource->Controller->Type == SystemInterruptControllerCascade) {
        return __SetCascadeLineEnabled(resource, enable);
    }
    if (resource->Controller->Type != SystemInterruptControllerMessage) {
        status = InterruptConfigure(resource, enable);
        if (status != OS_EOK) {
            ERROR("InterruptControllerSetEnabled: InterruptConfigure line %d, enable %d failed: %u",
                  resource->Line, enable, status);
        }
        return status;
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
// reservation), so a cascade line is always released.
static oserr_t
__ReleaseCascadeLine(
    _In_ const InterruptControllerResource_t* resource)
{
    const SystemInterruptCascadeController_t* cascade = &resource->Controller->Cascade;
    oserr_t                                   status;

    status = cascade->Operations.Release(cascade->Context, __CascadeLine(resource));
    if (status != OS_EOK) {
        ERROR("InterruptControllerRelease: Release cascade controller %u, line %d failed: %u",
              resource->Controller->Id, __CascadeLine(resource), status);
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

    TRACE("InterruptControllerRelease(type=%u, controller=%u, index=%u, retire=%d)",
          resource->Controller->Type, resource->Controller->Id, resource->TableIndex, retire);
    if (resource->Controller->Type == SystemInterruptControllerCascade) {
        return __ReleaseCascadeLine(resource);
    }
    if (resource->Controller->Type != SystemInterruptControllerMessage) {
        return OS_EOK;
    }
    backend = &resource->Controller->Message.Backend;
    status = backend->Operations.Release(backend->Context, resource, retire);
    if (status != OS_EOK) {
        ERROR("InterruptControllerRelease: Release controller %u, index %u, retire %d failed: %u",
              resource->Controller->Id, resource->TableIndex, retire, status);
    }
    return status;
}
