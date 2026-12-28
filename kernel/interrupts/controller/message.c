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
 * Message interrupt controller registration, lookup, and the message interrupts
 * of single PCI functions.
 */

//#define __TRACE

#include <debug.h>
#include <heap.h>
#include <limits.h>
#include <os/types/interrupt_controller.h>
#include <string.h>

#include "internal.h"

static uuid_t g_messageControllerIdGen;

// The calls of a platform where each PCI function has a controller of its own.
// Both are NULL on every other platform. Written once on the boot CPU, before
// the other CPUs and user space start, and only read after that. Starting them
// makes the write visible to them, so readers take no lock.
static struct InterruptPciMessageOperations g_pciMessageOperations;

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

    for (controller = g_interruptControllers; controller != NULL; controller = controller->Link) {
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
InterruptMessageControllerCreate(
    _In_  const InterruptMessageControllerIdentity_t* identity,
    _In_  const struct InterruptMessageBackend*       backend,
    _Out_ uuid_t*                                     idOut)
{
    SystemInterruptController_t* controller;
    oserr_t                      status = OS_EOK;

    TRACE("InterruptMessageControllerCreate(identity=%p, backend=%p)", identity, backend);
    if (__ControllerInInterruptContext() || idOut == NULL) {
        WARNING("InterruptMessageControllerCreate: interrupt context or missing output");
        return OS_EINVALPARAMS;
    }
    
    status = __ValidateInterruptMessageBackend(backend);
    if (status != OS_EOK) {
        return status;
    }

    if (!__ValidControllerQuery(identity)) {
        WARNING("InterruptMessageControllerCreate: invalid identity");
        return OS_EINVALPARAMS;
    }
    
    controller = kmalloc(sizeof(SystemInterruptController_t));
    if (controller == NULL) {
        ERROR("InterruptMessageControllerCreate: allocation failed for kind %u, node %u, requester %x",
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
            WARNING("InterruptMessageControllerCreate: duplicate kind %u, node %u, requester %x",
                    identity->Kind, identity->FirmwareNode, identity->RequesterId);
        } else {
            ERROR("InterruptMessageControllerCreate: controller IDs exhausted");
        }
        kfree(controller);
        return status;
    }
    TRACE("InterruptMessageControllerCreate: controller %u, kind %u, node %u, requester %x",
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

oserr_t
InterruptPciMessageRegisterOperations(
    _In_ const struct InterruptPciMessageOperations* operations)
{
    TRACE("InterruptPciMessageRegisterOperations(operations=%p)", operations);
    if (operations == NULL || operations->CreateController == NULL || operations->GetDoorbellPage == NULL) {
        WARNING("InterruptPciMessageRegisterOperations: missing CreateController or GetDoorbellPage callback");
        return OS_EINVALPARAMS;
    }

    if (g_pciMessageOperations.CreateController != NULL) {
        WARNING("InterruptPciMessageRegisterOperations: the platform has registered its operations already");
        return OS_EEXISTS;
    }
    g_pciMessageOperations = *operations;
    return OS_EOK;
}

oserr_t
InterruptPciMessageGetDoorbellPage(
    _In_  uint32_t  segment,
    _In_  uint16_t  requesterId,
    _Out_ uint64_t* doorbellPageOut)
{
    if (g_pciMessageOperations.GetDoorbellPage == NULL) {
        TRACE("InterruptPciMessageGetDoorbellPage: %u:%04x has no doorbell to map on this platform",
              segment, requesterId);
        return OS_ENOTSUPPORTED;
    }
    return g_pciMessageOperations.GetDoorbellPage(segment, requesterId, doorbellPageOut);
}

// Asks the platform to create the controller of a PCI function that has none
// yet. Called without g_controllerLock held, because the platform allocates
// and takes a mutex.
// Two callers can ask for the same function at the same time. The platform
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

    if (g_pciMessageOperations.CreateController == NULL) {
        TRACE("__CreatePciFunctionController: PCI function %u:%04x has no controller of its own on this platform",
              query->FirmwareNode, query->RequesterId);
        return OS_ENOTSUPPORTED;
    }

    status = g_pciMessageOperations.CreateController(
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
        ERROR("__CreatePciFunctionController: CreateController for PCI function %u:%04x failed: %u",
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
    // platform. Every other controller is registered during platform
    // start, so an unknown identity has none.
    if (query->Kind == InterruptMessageControllerKindPciFunction) {
        return __CreatePciFunctionController(query, idOut);
    }

    TRACE("InterruptMessageControllerResolve: no controller for kind %u, node %u, requester %x",
          query->Kind, query->FirmwareNode, query->RequesterId);
    return OS_ENOTSUPPORTED;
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
    for (controller = g_interruptControllers; controller != NULL; controller = controller->Link) {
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
