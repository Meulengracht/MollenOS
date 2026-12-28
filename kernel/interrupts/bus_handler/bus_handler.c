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
 * A bus handler is a callback of a bus driver. It runs after the device's
 * interrupt handler to acknowledge the bus hardware. The device driver only
 * needs to handle its own interrupt.
 */

#include <arch/thread.h>
#include <interrupts/bus_handler.h>
#include <interrupts_bus_handler/bus_handler.h>
#include <interrupts/resources.h>
#include <debug.h>
#include <heap.h>
#include <spinlock.h>
#include <string.h>
#include <limits.h>

/**
 * @brief Lifecycle state of a bus handler's resource mappings.
 * Empty: no mappings exist.
 * Ready: all required mappings succeeded; groups may use this bus handler.
 * CleanupPending: a bind or release failed and left mappings behind that must
 * be cleared before the bus handler can be bound again.
 */
enum __BusHandlerState {
    __BusHandlerEmpty = 0,
    __BusHandlerReady,
    __BusHandlerCleanupPending
};

/**
 * @brief A bus handler and the kernel mappings needed to run it.
 * Each attached group vector adds one to References. All vectors must stop
 * using the bus handler before it can be released. No interrupt vector is reserved.
 * Updating blocks attachment and other changes while mapping or cleanup runs.
 */
struct InterruptBusHandler {
    struct InterruptBusHandler* Next;
    uuid_t                      Handle;
    uuid_t                      Owner;
    unsigned int                References;
    int                         Updating;
    enum __BusHandlerState      State;
    InterruptResourceTable_t    Resources;
};

static Spinlock_t                  g_busHandlersLock = OS_SPINLOCK_INIT;
static struct InterruptBusHandler* g_busHandlers;
static uuid_t                      g_busHandlerIdGen;

static struct InterruptBusHandler*
__FindBusHandler(
    _In_ uuid_t handle)
{
    struct InterruptBusHandler* handler;

    // The caller must hold g_busHandlersLock while walking the list.
    // This lookup does not add a reference to the bus handler.
    for (handler = g_busHandlers; handler != NULL; handler = handler->Next) {
        if (handler->Handle == handle) {
            return handler;
        }
    }
    return NULL;
}

static oserr_t
__BeginBusHandlerUpdate(
    _In_  uuid_t                       handle,
    _Out_ struct InterruptBusHandler** handlerOut)
{
    struct InterruptBusHandler* handler;
    oserr_t                     status = OS_EOK;

    // Check the calling process and group references under the same lock.
    // A group must not attach between this check and the mapping changes.
    SpinlockAcquireIrq(&g_busHandlersLock);
    handler = __FindBusHandler(handle);
    if (handler == NULL) {
        status = OS_ENOENT;
    } else if (handler->Owner != InterruptCurrentOwner()) {
        status = OS_EPERMISSIONS;
    } else if (handler->Updating || handler->References != 0) {
        status = OS_EBUSY;
    } else {
        // Mapping may wait for memory. Mark the bus handler busy before releasing
        // the lock, as we cannot hold a spinlock while waiting.
        handler->Updating = 1;
        *handlerOut = handler;
    }
    SpinlockReleaseIrq(&g_busHandlersLock);
    return status;
}

oserr_t
InterruptBusHandlerCreate(
    _Out_ uuid_t* handleOut)
{
    struct InterruptBusHandler* handler;

    // Create the handle before binding resources so the bus can retry cleanup
    // if binding fails.
    handler = kmalloc(sizeof(struct InterruptBusHandler));
    if (handler == NULL) {
        return OS_EOOM;
    }

    memset(handler, 0, sizeof(struct InterruptBusHandler));
    handler->Owner = InterruptCurrentOwner();

    SpinlockAcquireIrq(&g_busHandlersLock);
    if (g_busHandlerIdGen == UINT32_MAX) {
        SpinlockReleaseIrq(&g_busHandlersLock);
        kfree(handler);
        return OS_EOVERFLOW;
    }

    // Never reuse handles. A delayed request must not find a new bus handler
    // after the original one has been released.
    handler->Handle = ++g_busHandlerIdGen;
    handler->Next = g_busHandlers;
    g_busHandlers = handler;
    *handleOut = handler->Handle;
    SpinlockReleaseIrq(&g_busHandlersLock);
    return OS_EOK;
}

oserr_t
InterruptBusHandlerBind(
    _In_ uuid_t                    handle,
    _In_ InterruptResourceTable_t* resources)
{
    struct InterruptBusHandler* handler;
    oserr_t                     status;

    status = InterruptValidateResources(resources);
    if (status != OS_EOK) {
        return status;
    }
    
    status = __BeginBusHandlerUpdate(handle, &handler);
    if (status != OS_EOK) {
        return status;
    }

    // A failed bind may leave mappings behind. Cleanup must finish before
    // binding again.
    if (handler->State != __BusHandlerEmpty) {
        status = OS_EBUSY;
    } else {
        // Bus handlers use the same mapping rules as device handlers.
        // Keep any remaining mappings in Resources so cleanup can be retried.
        // Allow attachment only after all mappings succeed.
        status = InterruptResolveResources(handle, resources, &handler->Resources);
        if (status == OS_EOK) {
            handler->State = __BusHandlerReady;
        } else if (handler->Resources.Handler != NULL) {
            handler->State = __BusHandlerCleanupPending;
        }
    }
    SpinlockAcquireIrq(&g_busHandlersLock);
    handler->Updating = 0;
    SpinlockReleaseIrq(&g_busHandlersLock);
    return status;
}

// Remove the bus handler's mappings, then free the record. The caller has set
// Updating. A record that groups still use keeps its place in the list without
// mappings, and OS_EBUSY is returned. Only the cleanup after a bus process
// ended can get there, when a detach could not change a reservation and the
// group kept its reference.
static oserr_t
__ReleaseBusHandler(
    _In_ struct InterruptBusHandler* handler)
{
    struct InterruptBusHandler** link;
    oserr_t                      status;

    // Move out of Ready before cleanup so an unmap failure cannot allow attachment.
    handler->State = __BusHandlerCleanupPending;
    status = InterruptReleaseResources(handler->Handle, &handler->Resources);
    SpinlockAcquireIrq(&g_busHandlersLock);
    if (status != OS_EOK) {
        // Keep the handle and remaining mappings so the bus can retry release.
        handler->Updating = 0;
        SpinlockReleaseIrq(&g_busHandlersLock);
        return status;
    }
    handler->State = __BusHandlerEmpty;

    if (handler->References != 0) {
        handler->Updating = 0;
        SpinlockReleaseIrq(&g_busHandlersLock);
        return OS_EBUSY;
    }

    link = &g_busHandlers;
    while (*link != handler) {
        link = &(*link)->Next;
    }
    *link = handler->Next;

    SpinlockReleaseIrq(&g_busHandlersLock);
    kfree(handler);
    return OS_EOK;
}

oserr_t
InterruptBusHandlerRelease(
    _In_ uuid_t handle)
{
    struct InterruptBusHandler* handler;
    oserr_t                     status;

    status = __BeginBusHandlerUpdate(handle, &handler);
    if (status != OS_EOK) {
        return status;
    }

    // No groups reference the bus handler now. Each group drops its reference
    // after its vectors have stopped using the bus handler.
    return __ReleaseBusHandler(handler);
}

// Find the bus handler of the process with the lowest handle above cursor, and
// set Updating on it. Handles are never reused and only grow, so a walk in
// handle order sees each bus handler once, even when the list changes between
// two calls. Returns OS_ENOENT when no bus handler is left, or OS_EBUSY when the
// next one is being changed by another thread.
static oserr_t
__BeginNextProcessBusHandler(
    _In_  uuid_t                       process,
    _In_  uuid_t                       cursor,
    _Out_ struct InterruptBusHandler** handlerOut)
{
    struct InterruptBusHandler* handler;
    struct InterruptBusHandler* next = NULL;
    oserr_t                     status = OS_EOK;

    SpinlockAcquireIrq(&g_busHandlersLock);
    for (handler = g_busHandlers; handler != NULL; handler = handler->Next) {
        if (handler->Owner == process && handler->Handle > cursor &&
            (next == NULL || handler->Handle < next->Handle)) {
            next = handler;
        }
    }

    if (next == NULL) {
        status = OS_ENOENT;
    } else if (next->Updating) {
        status = OS_EBUSY;
    } else {
        next->Updating = 1;
        *handlerOut = next;
    }
    SpinlockReleaseIrq(&g_busHandlersLock);
    return status;
}

void
InterruptBusHandlerReleaseProcess(
    _In_  uuid_t        process,
    _Out_ unsigned int* releasedOut,
    _Out_ unsigned int* failedOut)
{
    struct InterruptBusHandler* handler;
    uuid_t                      cursor = UUID_INVALID;
    uuid_t                      handle;
    oserr_t                     status;

    *releasedOut = 0;
    *failedOut = 0;
    for (;;) {
        status = __BeginNextProcessBusHandler(process, cursor, &handler);
        if (status == OS_ENOENT) {
            break;
        }

        // Only a call of the process that created the bus handler sets Updating,
        // and every call clears it again before it returns. The threads of
        // that process are gone, so this wait ends after a few yields at most.
        if (status == OS_EBUSY) {
            ArchThreadYield();
            continue;
        }

        handle = handler->Handle;
        cursor = handle;
        status = __ReleaseBusHandler(handler);
        if (status == OS_EBUSY) {
            ERROR("InterruptBusHandlerReleaseProcess: callback %u of process %u is still used by a group, "
                  "its record is kept without mappings", handle, process);
            (*failedOut)++;
        } else if (status != OS_EOK) {
            ERROR("InterruptBusHandlerReleaseProcess: releasing callback %u of process %u failed: %u",
                  handle, process, status);
            (*failedOut)++;
        } else {
            (*releasedOut)++;
        }
    }
}

oserr_t
InterruptBusHandlerAcquire(
    _In_  uuid_t                       handle,
    _Out_ struct InterruptBusHandler** handlerOut)
{
    struct InterruptBusHandler* handler;
    oserr_t                     status = OS_EOK;

    // Mapping runs outside this lock with Updating set. Check Updating before
    // reading State, as the mapping code may still be changing it.
    // The reference count must not wrap to zero, which would allow release
    // while groups are still using the bus handler.
    SpinlockAcquireIrq(&g_busHandlersLock);
    handler = __FindBusHandler(handle);
    if (handler == NULL) {
        status = OS_ENOENT;
    } else if (handler->Owner != InterruptCurrentOwner()) {
        status = OS_EPERMISSIONS;
    } else if (handler->Updating || handler->State != __BusHandlerReady || handler->References == UINT_MAX) {
        status = OS_EBUSY;
    } else {
        // Each group vector needs a reference, even if several share this
        // bus handler. All references must be dropped before release.
        handler->References++;
        *handlerOut = handler;
    }
    SpinlockReleaseIrq(&g_busHandlersLock);
    return status;
}

void
InterruptBusHandlerPut(
    _In_Opt_ struct InterruptBusHandler* handler)
{
    if (handler == NULL) {
        return;
    }
    // The bus must release the handle after the last group stops using it.
    SpinlockAcquireIrq(&g_busHandlersLock);
    handler->References--;
    SpinlockReleaseIrq(&g_busHandlersLock);
}

void
InterruptBusHandlerInvoke(
    _In_Opt_ struct InterruptBusHandler* handler,
    _In_     InterruptFunctionTable_t*   table)
{
    if (handler != NULL) {
        // The device handler has finished, but the caller is still an active
        // interrupt reader. Unbinding therefore waits for the bus handler too.
        // The group's reference keeps this pointer valid without a lookup or lock.
        // Run even if the device found no work, as the bus hardware may still
        // need acknowledgement. Ignore the result to preserve the device's result.
        handler->Resources.Handler(table, &handler->Resources);
    }
}
