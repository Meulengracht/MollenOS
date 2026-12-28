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
 * GICv3 ITS devices and their message controllers (see its-unit.h)
 *
 * Each device that sends message interrupts through an ITS has one record
 * and one message controller. An ordinal of the controller is an EventID of
 * the device, the number the device writes to the doorbell (GITS_TRANSLATER).
 * The ITS turns that write into an LPI through the device's ITT (Interrupt
 * Translation Table), which the kernel fills with commands: MAPD gives the
 * ITS the ITT, MAPTI maps one EventID to an LPI, DISCARD removes it again.
 *
 * Locks, in the order they are taken:
 *   g_itsDeviceMutex: one, global. Serializes creating records, the device
 *     lists of the units, the device states and every AllocateOrdinal.
 *     Thread context only.
 *   Arm64ItsDevice.EventLock: one per device, taken with interrupts off.
 *     Guards the event states, which SetEnabled and Release change in any
 *     context. Held only to read or change a state, never while a command is
 *     sent, an LPI is taken or freed, or a line is logged.
 *   The unit's spinlock and the LPI spinlock are taken inside
 *   Arm64ItsSendCommands and the Arm64GicLpi functions. They are never taken
 *   while EventLock is held, so no two spinlocks of this code nest.
 * The interrupt core calls SetEnabled under its own dispatch spinlock. The
 * spinlocks here are always taken after the core's locks, and no call goes
 * back into the interrupt core under them.
 * AllocateOrdinal of a device behind a started SMMU asks the DMA code for the
 * doorbell's device address (DMADoorbellGetPciDeviceAddress) with
 * g_itsDeviceMutex held. The DMA locks are taken after it, and no DMA code
 * calls into this file.
 */

#include <interrupts/controller.h>
#include <debug.h>
#include <dma/doorbell.h>
#include <heap.h>
#include <mutex.h>
#include <spinlock.h>
#include <string.h>

#include <arm64/lpi.h>
#include "its-unit.h"
#include "its-registers.h"

/**
 * @brief Where a device is with its ITT. Only changed under g_itsDeviceMutex.
 */
enum __ItsDeviceState {
    // No ITT is allocated yet. No allocation was ever tried.
    ItsDeviceNoTable = 0,
    // The ITT is allocated, but the ITS has not taken it (MAPD not sent or
    // failed). The ITT is kept: after a failed MAPD the ITS may already use
    // it, so the page cannot go back to the pool. The next allocation sends
    // MAPD again with the same ITT.
    ItsDeviceTableAllocated,
    // MAPD and SYNC completed. Events can be mapped.
    ItsDeviceMapped
};

/**
 * @brief Where one EventID of a device is. Only changed under the device's
 * EventLock. Free to Mapping and Mapping to Mapped happen in AllocateOrdinal,
 * Mapped to Releasing and Releasing to Free in Release.
 */
enum __ItsEventState {
    // No LPI and no mapping. AllocateOrdinal may take it.
    ItsEventFree = 0,
    // AllocateOrdinal took the event and is sending commands for it.
    ItsEventMapping,
    // The event is mapped to its LPI. SetEnabled and Release may use it.
    ItsEventMapped,
    // Release is removing the mapping (DISCARD).
    ItsEventReleasing,
    // A command group for the event failed, so what the ITS holds for it is
    // unknown. The ITS may still map the EventID to the LPI, so the LPI stays
    // taken and the event is never handed out again, until reboot.
    ItsEventUnusable
};

/**
 * @brief One EventID of a device.
 *
 * State: Where the event is.
 * Lpi:   The interrupt ID of its LPI while Mapping (once taken), Mapped,
 *        Releasing or Unusable. 0 when no LPI belongs to it.
 */
struct __ItsEvent {
    enum __ItsEventState State;
    uint32_t             Lpi;
};

/**
 * @brief The record of one device on one unit, and the context of its
 * message controller.
 *
 * Link:       The next record of the unit. Under g_itsDeviceMutex.
 * Unit:       The unit the device writes to.
 * DeviceId:   The DeviceID the device's writes carry.
 * Identity:   The identity the controller is registered under, for logs and
 *             for the doorbell lookup of a translated device.
 * State:      Where the device is with its ITT. Under g_itsDeviceMutex.
 * Itt:        The ITT page, once allocated. Kept until shutdown.
 * EventBits:  The number of EventID bits the ITT covers.
 * EventCount: The number of EventIDs, 1 << EventBits. The capacity of the
 *             controller.
 * EventLock:  Guards Events. Taken with interrupts off.
 * Events:     One entry per EventID.
 *
 * DoorbellAddress tells which address the device writes its messages to. It
 * is set when the controller is created and never changes.
 */
struct Arm64ItsDevice {
    struct Arm64ItsDevice*               Link;
    Arm64ItsUnit_t*                      Unit;
    uint32_t                             DeviceId;
    InterruptMessageControllerIdentity_t Identity;
    enum Arm64ItsDoorbellAddress         DoorbellAddress;
    enum __ItsDeviceState                State;
    struct SystemMemoryAllocation        Itt;
    unsigned int                         EventBits;
    unsigned int                         EventCount;
    Spinlock_t                           EventLock;
    struct __ItsEvent                    Events[ARM64_ITS_DEVICE_EVENT_LIMIT];
};

static Mutex_t g_itsDeviceMutex = OS_MUTEX_INIT(MUTEX_FLAG_PLAIN);

// Take a free event for AllocateOrdinal: Free becomes Mapping. Any other
// state means the event is in use or unusable, and the answer is OS_EBUSY, so
// the interrupt core tries the next ordinal.
static oserr_t
__TakeEvent(
    _In_ struct Arm64ItsDevice* device,
    _In_ uint32_t               eventId)
{
    struct __ItsEvent* event = &device->Events[eventId];
    oserr_t            status = OS_EBUSY;

    SpinlockAcquireIrq(&device->EventLock);
    if (event->State == ItsEventFree) {
        event->State = ItsEventMapping;
        status = OS_EOK;
    }
    SpinlockReleaseIrq(&device->EventLock);
    return status;
}

// Move an event from Mapping or Releasing to state, with its LPI.
static void
__SetEventState(
    _In_ struct Arm64ItsDevice* device,
    _In_ uint32_t               eventId,
    _In_ enum __ItsEventState   state,
    _In_ uint32_t               lpi)
{
    struct __ItsEvent* event = &device->Events[eventId];

    SpinlockAcquireIrq(&device->EventLock);
    event->State = state;
    event->Lpi = lpi;
    SpinlockReleaseIrq(&device->EventLock);
}

// Make sure the ITS has the device's ITT, on its first allocation: allocate
// the ITT, make sure the device table has an entry for the DeviceID, then send
// MAPD and SYNC. A device that is already mapped needs nothing. A failure is
// logged and leaves the device as it was, except that an allocated ITT is
// kept for the next try. Requires g_itsDeviceMutex.
static oserr_t
__MapDevice(
    _In_ struct Arm64ItsDevice* device)
{
    Arm64ItsUnit_t*        unit = device->Unit;
    struct Arm64ItsCommand commands[2];
    oserr_t                status;

    if (device->State == ItsDeviceMapped) {
        return OS_EOK;
    }

    if (device->State == ItsDeviceNoTable) {
        status = Arm64ItsAllocateTable(unit, "ITT", ARM64_ITS_ITT_SIZE, ARM64_ITS_ITT_SIZE, &device->Itt);
        if (status != OS_EOK) {
            ERROR("__MapDevice: GICv3 ITS %u: no ITT for DeviceID %u: %u",
                unit->Description->Identifier, device->DeviceId, status);
            return status;
        }
        device->State = ItsDeviceTableAllocated;
    }

    status = Arm64ItsPrepareDeviceEntry(unit, device->DeviceId);
    if (status != OS_EOK) {
        ERROR("__MapDevice: GICv3 ITS %u: no device table entry for DeviceID %u: %u",
            unit->Description->Identifier, device->DeviceId, status);
        return status;
    }

    Arm64ItsCommandMapd(&commands[0], device->DeviceId, device->EventBits, device->Itt.PhysicalBase);
    Arm64ItsCommandSync(&commands[1], unit->Target);
    status = Arm64ItsSendCommands(unit, commands, 2);
    if (status != OS_EOK) {
        ERROR("__MapDevice: GICv3 ITS %u: MAPD of DeviceID %u (ITT %llx) failed: %u",
            unit->Description->Identifier, device->DeviceId, device->Itt.PhysicalBase, status);
        return status;
    }
    device->State = ItsDeviceMapped;

    // One line per device that really uses the ITS, at the level of the
    // line that reports the unit as on.
    DEBUG("GICv3 ITS device mapped: id=%u device-id=%u itt=%llx event-id-bits=%u node=%u requester=%04x",
        unit->Description->Identifier, device->DeviceId, device->Itt.PhysicalBase, device->EventBits,
        device->Identity.FirmwareNode, device->Identity.RequesterId);
    return OS_EOK;
}

// Put an LPI back in the free set. A failure is logged. The LPI then stays
// taken, which costs one LPI and nothing else.
static void
__FreeLpi(
    _In_ struct Arm64ItsDevice* device,
    _In_ uint32_t               eventId,
    _In_ uint32_t               lpi)
{
    oserr_t status;

    status = Arm64GicLpiFree(lpi);
    if (status != OS_EOK) {
        ERROR("__FreeLpi: GICv3 ITS %u: freeing LPI %u of DeviceID %u EventID %u failed, it stays taken: %u",
            device->Unit->Description->Identifier, lpi, device->DeviceId, eventId, status);
    }
}

// Take the lowest free LPI and write its property byte in the disabled
// state, so it cannot be delivered before SetEnabled.
static oserr_t
__TakeLpi(
    _In_  struct Arm64ItsDevice* device,
    _In_  uint32_t               eventId,
    _Out_ uint32_t*              lpiOut)
{
    unsigned int lpi;
    oserr_t      status;

    status = Arm64GicLpiAllocate(&lpi);
    if (status != OS_EOK) {
        ERROR("__TakeLpi: GICv3 ITS %u: no LPI for DeviceID %u EventID %u: %u",
            device->Unit->Description->Identifier, device->DeviceId, eventId, status);
        return status;
    }

    status = Arm64GicLpiSetEnabled(lpi, false);
    if (status != OS_EOK) {
        ERROR("__TakeLpi: GICv3 ITS %u: disabling LPI %u for DeviceID %u EventID %u failed: %u",
            device->Unit->Description->Identifier, lpi, device->DeviceId, eventId, status);
        __FreeLpi(device, eventId, lpi);
        return status;
    }
    *lpiOut = lpi;
    return OS_EOK;
}

// Map an event to its LPI and collection 0 (MAPTI), make the redistributor
// read the LPI's property byte (INV), and wait until it has (SYNC). The
// barrier that Arm64ItsSendCommands issues before the ITS reads the commands
// also makes the property byte reach RAM before INV.
static oserr_t
__MapEvent(
    _In_ struct Arm64ItsDevice* device,
    _In_ uint32_t               eventId,
    _In_ uint32_t               lpi)
{
    Arm64ItsUnit_t*        unit = device->Unit;
    struct Arm64ItsCommand commands[3];
    oserr_t                status;

    Arm64ItsCommandMapti(&commands[0], device->DeviceId, eventId, lpi, ARM64_ITS_BOOT_COLLECTION);
    Arm64ItsCommandInv(&commands[1], device->DeviceId, eventId);
    Arm64ItsCommandSync(&commands[2], unit->Target);
    status = Arm64ItsSendCommands(unit, commands, 3);
    if (status != OS_EOK) {
        ERROR("__MapEvent: GICv3 ITS %u: MAPTI of DeviceID %u EventID %u to LPI %u failed, the event "
              "and the LPI are not used again: %u",
            unit->Description->Identifier, device->DeviceId, eventId, lpi, status);
    }
    return status;
}

// Find the event a resource names and check that it is mapped to the LPI of
// the resource. When it is, the event is moved to next in the same step, so
// a check and its change cannot be split. Logs and answers OS_EINVALPARAMS
// when the event is not mapped to that LPI.
static oserr_t
__UseMappedEvent(
    _In_  struct Arm64ItsDevice*               device,
    _In_  const InterruptControllerResource_t* resource,
    _In_  enum __ItsEventState                 next,
    _In_  const char*                          caller,
    _Out_ uint32_t*                            eventIdOut)
{
    struct __ItsEvent*   event;
    enum __ItsEventState state;
    uint32_t             lpi;

    if (resource->Token >= device->EventCount) {
        ERROR("%s: GICv3 ITS %u: DeviceID %u has no EventID %llu",
            caller, device->Unit->Description->Identifier, device->DeviceId, (uint64_t)resource->Token);
        return OS_EINVALPARAMS;
    }

    event = &device->Events[resource->Token];
    SpinlockAcquireIrq(&device->EventLock);
    state = event->State;
    lpi = event->Lpi;
    if (state == ItsEventMapped && lpi == resource->TableIndex) {
        event->State = next;
    }
    SpinlockReleaseIrq(&device->EventLock);

    if (state != ItsEventMapped || lpi != resource->TableIndex) {
        ERROR("%s: GICv3 ITS %u: DeviceID %u EventID %llu is not mapped to LPI %u (state %u, LPI %u)",
            caller, device->Unit->Description->Identifier, device->DeviceId, (uint64_t)resource->Token,
            resource->TableIndex, state, lpi);
        return OS_EINVALPARAMS;
    }
    *eventIdOut = (uint32_t)resource->Token;
    return OS_EOK;
}

// Send INV and SYNC for an event, so the redistributor reads its LPI's
// property byte again.
static oserr_t
__InvalidateEvent(
    _In_ struct Arm64ItsDevice* device,
    _In_ uint32_t               eventId)
{
    struct Arm64ItsCommand commands[2];

    Arm64ItsCommandInv(&commands[0], device->DeviceId, eventId);
    Arm64ItsCommandSync(&commands[1], device->Unit->Target);
    return Arm64ItsSendCommands(device->Unit, commands, 2);
}

// Capacity of the message backend: the number of EventIDs of the ITT.
static uint32_t
__ItsCapacity(
    _In_ void* context)
{
    struct Arm64ItsDevice* device = context;

    return device->EventCount;
}

// The address the device writes its EventIDs to: GITS_TRANSLATER. A device
// whose DMA does not go through a started SMMU writes to its physical
// address. Behind a started SMMU the write is translated in the device's DMA
// domain, which maps the doorbell page at a device address of its own, so the
// device writes to that address plus the register's offset in the page. The
// domain can be destroyed and created again while this record lives, so the
// address is asked for every time and never kept. Requires g_itsDeviceMutex.
static oserr_t
__FindMessageAddress(
    _In_  struct Arm64ItsDevice* device,
    _In_  uint32_t               eventId,
    _Out_ uint64_t*              addressOut)
{
    Arm64ItsUnit_t* unit = device->Unit;
    uint64_t        translater = unit->Description->Base + GITS_TRANSLATER;
    uint64_t        page = Arm64ItsDoorbellPage(unit);
    uint64_t        deviceAddress;
    oserr_t         status;

    if (device->DoorbellAddress == Arm64ItsDoorbellPhysical) {
        *addressOut = translater;
        return OS_EOK;
    }

    status = DMADoorbellGetPciDeviceAddress(
        device->Identity.FirmwareNode,
        device->Identity.RequesterId,
        page,
        &deviceAddress
    );
    if (status != OS_EOK) {
        ERROR("__FindMessageAddress: GICv3 ITS %u: DeviceID %u EventID %u (segment %u requester %04x) gets no "
              "message, the DMA domain of the function does not map doorbell page %llx: %u",
            unit->Description->Identifier, device->DeviceId, eventId, device->Identity.FirmwareNode,
            device->Identity.RequesterId, page, status);
        return status;
    }
    *addressOut = deviceAddress + (translater - page);
    return OS_EOK;
}

// AllocateOrdinal of the message backend. Thread context, may sleep. The
// steps, each undone when a later one fails:
//   1. Find the message address. Nothing is taken yet, so a failure needs no
//      undo. A device behind a started SMMU whose domain is gone fails here.
//   2. Take the event (ordinal = EventID). A busy or unusable one is OS_EBUSY.
//   3. On the device's first allocation, give the ITS the device's ITT.
//      Undone: the event is free again (an allocated ITT is kept).
//   4. Take an LPI, disabled. Undone: the event is free again.
//   5. Map the event to the LPI. Undone: nothing. Once a command named the
//      LPI, the ITS may hold the mapping, so the event becomes unusable and
//      the LPI stays taken. The answer is the one of Arm64ItsSendCommands,
//      OS_EDEVFAULT, as the unit has failed.
//   6. Fill the resource.
static oserr_t
__ItsAllocateOrdinal(
    _In_    void*                          context,
    _In_    uint32_t                       ordinal,
    _InOut_ InterruptControllerResource_t* resource)
{
    struct Arm64ItsDevice* device = context;
    Arm64ItsUnit_t*        unit = device->Unit;
    uint64_t               address;
    uint32_t               lpi;
    oserr_t                status;

    if (ordinal >= device->EventCount) {
        ERROR("__ItsAllocateOrdinal: GICv3 ITS %u: EventID %u of DeviceID %u is past the %u events of its ITT",
            unit->Description->Identifier, ordinal, device->DeviceId, device->EventCount);
        return OS_EINVALPARAMS;
    }

    MutexLock(&g_itsDeviceMutex);
    status = __FindMessageAddress(device, ordinal, &address);
    if (status != OS_EOK) {
        goto unlock;
    }

    status = __TakeEvent(device, ordinal);
    if (status != OS_EOK) {
        goto unlock;
    }

    status = __MapDevice(device);
    if (status != OS_EOK) {
        __SetEventState(device, ordinal, ItsEventFree, 0);
        goto unlock;
    }

    status = __TakeLpi(device, ordinal, &lpi);
    if (status != OS_EOK) {
        __SetEventState(device, ordinal, ItsEventFree, 0);
        goto unlock;
    }

    status = __MapEvent(device, ordinal, lpi);
    if (status != OS_EOK) {
        __SetEventState(device, ordinal, ItsEventUnusable, lpi);
        goto unlock;
    }
    __SetEventState(device, ordinal, ItsEventMapped, lpi);

    // One line per mapped event, at the level of the line of a mapped device.
    // It prints once per reservation of a message, so a boot log shows
    // whether a driver that reserves again gets its old LPI back.
    DEBUG("GICv3 ITS event mapped: id=%u device-id=%u event-id=%u lpi=%u",
        unit->Description->Identifier, device->DeviceId, ordinal, lpi);

    resource->TableIndex      = lpi;
    resource->Token           = ordinal;
    resource->Line            = INTERRUPT_NONE;
    resource->Message.Address = address;
    resource->Message.Data    = ordinal;

unlock:
    MutexUnlock(&g_itsDeviceMutex);
    return status;
}

// Set the enable bit of an event's LPI, then make the redistributor read it
// (INV and SYNC). A failed unit cannot run INV, so the bit is not set at all
// then. When INV fails after the bit was set, the bit is cleared again, so a
// failure always leaves delivery off.
static oserr_t
__EnableEvent(
    _In_ struct Arm64ItsDevice* device,
    _In_ uint32_t               eventId,
    _In_ uint32_t               lpi)
{
    Arm64ItsUnit_t* unit = device->Unit;
    oserr_t         status;
    oserr_t         undoStatus;

    if (unit->State != Arm64ItsUnitReady) {
        ERROR("__EnableEvent: GICv3 ITS %u failed, LPI %u of DeviceID %u EventID %u stays disabled",
            unit->Description->Identifier, lpi, device->DeviceId, eventId);
        return OS_EDEVFAULT;
    }

    status = Arm64GicLpiSetEnabled(lpi, true);
    if (status != OS_EOK) {
        ERROR("__EnableEvent: GICv3 ITS %u: enabling LPI %u of DeviceID %u EventID %u failed: %u",
            unit->Description->Identifier, lpi, device->DeviceId, eventId, status);
        return status;
    }

    status = __InvalidateEvent(device, eventId);
    if (status == OS_EOK) {
        return OS_EOK;
    }

    ERROR("__EnableEvent: GICv3 ITS %u: INV of DeviceID %u EventID %u (LPI %u) failed, the LPI stays disabled: %u",
        unit->Description->Identifier, device->DeviceId, eventId, lpi, status);
    undoStatus = Arm64GicLpiSetEnabled(lpi, false);
    if (undoStatus != OS_EOK) {
        ERROR("__EnableEvent: GICv3 ITS %u: clearing LPI %u again failed: %u",
            unit->Description->Identifier, lpi, undoStatus);
    }
    return status;
}

// Clear the enable bit of an event's LPI, then make the redistributor read
// it (INV and SYNC). This always completes, also when the unit has failed or
// INV fails. The interrupt core must be able to disable an interrupt before
// it can release it, so an error here would leave the interrupt reserved
// for good.
// When INV fails, the redistributor may keep using the old property byte, so
// the LPI can still arrive. That is harmless: the core stops calling the
// handler once the disable has returned, and removes the handler on release.
// An LPI that arrives on a table slot without an enabled handler is
// completed and no handler is called. Release then finds the unit failed and
// marks the event unusable, so the LPI is never handed out again.
static oserr_t
__DisableEvent(
    _In_ struct Arm64ItsDevice* device,
    _In_ uint32_t               eventId,
    _In_ uint32_t               lpi)
{
    Arm64ItsUnit_t* unit = device->Unit;
    oserr_t         status;

    status = Arm64GicLpiSetEnabled(lpi, false);
    if (status != OS_EOK) {
        ERROR("__DisableEvent: GICv3 ITS %u: disabling LPI %u of DeviceID %u EventID %u failed: %u",
            unit->Description->Identifier, lpi, device->DeviceId, eventId, status);
        return status;
    }

    status = __InvalidateEvent(device, eventId);
    if (status != OS_EOK) {
        ERROR("__DisableEvent: GICv3 ITS %u: INV of DeviceID %u EventID %u (LPI %u) failed, the LPI may "
              "still arrive and finds no handler: %u",
            unit->Description->Identifier, device->DeviceId, eventId, lpi, status);
    }
    return OS_EOK;
}

// SetEnabled of the message backend. Runs with interrupts off under the
// interrupt core's dispatch lock, so it takes no mutex and allocates
// nothing. The wait for the ITS is a poll of at most one second.
static oserr_t
__ItsSetEnabled(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    struct Arm64ItsDevice* device = context;
    uint32_t               eventId;
    oserr_t                status;

    status = __UseMappedEvent(device, resource, ItsEventMapped, "__ItsSetEnabled", &eventId);
    if (status != OS_EOK) {
        return status;
    }

    if (enable) {
        return __EnableEvent(device, eventId, resource->TableIndex);
    }
    return __DisableEvent(device, eventId, resource->TableIndex);
}

// Release of the message backend. Runs in thread context or, for a kernel
// handler that releases itself, in interrupt context, with no spinlock of the
// interrupt core held. So it takes no mutex.
// Steps: mark the event Releasing, send DISCARD and SYNC, mark it free, and
// free the LPI.
// The backend is registered with InterruptMessageLateWritesDropped, so the
// interrupt core frees the table slot after this call and may hand the LPI
// to another device right away. That is safe because:
//   1. The ITS checks the DeviceID of every doorbell write. After DISCARD it
//      drops every write for this DeviceID and EventID, so a write the device
//      sends late reaches no LPI.
//   2. DISCARD also clears the pending state of the LPI, so a write that
//      arrived while the LPI was disabled is not delivered to its next user.
//   3. The core only calls Release after it has disabled the interrupt and
//      waited for running handlers, or before the interrupt was ever enabled.
//      Once SYNC has completed, nothing can raise the LPI for its old user.
// So the core never asks to retire on this backend. If it does anyway, the
// LPI stays taken, so the table slot the core keeps and the LPI still agree.
// When the unit has failed, or DISCARD and SYNC fail, the promise does not
// hold. The ITS may still map the event to the LPI, and the LPI may still
// arrive (see __DisableEvent). The event becomes unusable, the LPI stays
// taken until reboot, and the call still answers OS_EOK. The core then frees
// the table slot as usual. That is consistent: the LPI is never handed out
// again, so no reservation asks for its slot again, and a late LPI on the
// free slot finds no handler and is completed. The core also requires that
// the release of a rollback succeeds (__ReserveInterrupt).
static oserr_t
__ItsRelease(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  retire)
{
    struct Arm64ItsDevice* device = context;
    Arm64ItsUnit_t*        unit = device->Unit;
    struct Arm64ItsCommand commands[2];
    uint32_t               eventId;
    uint32_t               lpi;
    oserr_t                status;

    status = __UseMappedEvent(device, resource, ItsEventReleasing, "__ItsRelease", &eventId);
    if (status != OS_EOK) {
        return status;
    }
    lpi = resource->TableIndex;

    Arm64ItsCommandDiscard(&commands[0], device->DeviceId, eventId);
    Arm64ItsCommandSync(&commands[1], unit->Target);
    status = Arm64ItsSendCommands(unit, commands, 2);
    if (status != OS_EOK) {
        __SetEventState(device, eventId, ItsEventUnusable, lpi);
        ERROR("__ItsRelease: GICv3 ITS %u: DISCARD of DeviceID %u EventID %u failed, the event and "
              "LPI %u are not used again: %u",
            unit->Description->Identifier, device->DeviceId, eventId, lpi, status);
        return OS_EOK;
    }

    __SetEventState(device, eventId, ItsEventFree, 0);
    if (!retire) {
        __FreeLpi(device, eventId, lpi);
    }
    return OS_EOK;
}

// Find the record of deviceId on a unit, or NULL. Requires g_itsDeviceMutex.
static struct Arm64ItsDevice*
__FindDevice(
    _In_ Arm64ItsUnit_t* unit,
    _In_ uint32_t        deviceId)
{
    struct Arm64ItsDevice* device;

    for (device = unit->Devices; device != NULL; device = device->Link) {
        if (device->DeviceId == deviceId) {
            return device;
        }
    }
    return NULL;
}

// Allocate a record for deviceId with every event free. The ITT covers at
// most ARM64_ITS_DEVICE_EVENT_BITS EventID bits, so it fits in one page, and
// fewer when the unit supports fewer.
static oserr_t
__CreateDevice(
    _In_  Arm64ItsUnit_t*                             unit,
    _In_  uint32_t                                    deviceId,
    _In_  const InterruptMessageControllerIdentity_t* identity,
    _In_  enum Arm64ItsDoorbellAddress                doorbellAddress,
    _Out_ struct Arm64ItsDevice**                     deviceOut)
{
    struct Arm64ItsDevice* device;

    device = kmalloc(sizeof(struct Arm64ItsDevice));
    if (device == NULL) {
        ERROR("__CreateDevice: GICv3 ITS %u: allocating the record of DeviceID %u failed",
            unit->Description->Identifier, deviceId);
        return OS_EOOM;
    }

    memset(device, 0, sizeof(struct Arm64ItsDevice));
    device->Unit       = unit;
    device->DeviceId   = deviceId;
    device->Identity   = *identity;
    device->State      = ItsDeviceNoTable;
    device->EventBits  = unit->EventIdBits < ARM64_ITS_DEVICE_EVENT_BITS ?
        unit->EventIdBits : ARM64_ITS_DEVICE_EVENT_BITS;
    device->EventCount = 1U << device->EventBits;
    device->DoorbellAddress = doorbellAddress;
    SpinlockConstruct(&device->EventLock);
    *deviceOut = device;
    return OS_EOK;
}

uint64_t
Arm64ItsDoorbellPage(
    _In_ const Arm64ItsUnit_t* unit)
{
    uint64_t translater = unit->Description->Base + GITS_TRANSLATER;

    return translater & ~(uint64_t)(ARM64_ITS_DOORBELL_PAGE_SIZE - 1U);
}

// A translated device is looked up by the segment and requester ID of its
// PciFunction identity, so no other identity can have a translated doorbell.
static bool
__DoorbellAddressValid(
    _In_ const InterruptMessageControllerIdentity_t* identity,
    _In_ enum Arm64ItsDoorbellAddress                doorbellAddress)
{
    if (doorbellAddress == Arm64ItsDoorbellPhysical) {
        return true;
    }
    return doorbellAddress == Arm64ItsDoorbellTranslated &&
        identity->Kind == InterruptMessageControllerKindPciFunction;
}

oserr_t
Arm64ItsCreateDeviceController(
    _In_  Arm64ItsUnit_t*                             unit,
    _In_  uint32_t                                    deviceId,
    _In_  const InterruptMessageControllerIdentity_t* identity,
    _In_  enum Arm64ItsDoorbellAddress                doorbellAddress,
    _Out_ uuid_t*                                     idOut)
{
    struct InterruptMessageBackend backend = {
        .Operations = {
            .Capacity        = __ItsCapacity,
            .AllocateOrdinal = __ItsAllocateOrdinal,
            .SetEnabled      = __ItsSetEnabled,
            .Release         = __ItsRelease
        },
        // DISCARD makes the ITS drop every later write of an event, so the
        // interrupt core may give a released LPI out again (see __ItsRelease).
        .LateWrites = InterruptMessageLateWritesDropped
    };
    struct Arm64ItsDevice* existing;
    struct Arm64ItsDevice* device;
    oserr_t                status;

    if (!__DoorbellAddressValid(identity, doorbellAddress)) {
        ERROR("Arm64ItsCreateDeviceController: GICv3 ITS %u: DeviceID %u of kind %u gets no doorbell address "
              "of kind %u",
            unit->Description->Identifier, deviceId, identity->Kind, doorbellAddress);
        return OS_EINVALPARAMS;
    }

    status = Arm64ItsCheckDeviceId(unit, deviceId);
    if (status != OS_EOK) {
        return status;
    }

    MutexLock(&g_itsDeviceMutex);

    // A DeviceID has one ITT, and a second MAPD would replace the first
    // device's ITT. So two identities cannot share a DeviceID. Each PCI
    // function gets its own controller, and functions that reach the ITS
    // under another function's requester ID (aliases) are not supported, so
    // a shared DeviceID is refused rather than shared.
    existing = __FindDevice(unit, deviceId);
    if (existing != NULL) {
        MutexUnlock(&g_itsDeviceMutex);
        ERROR("Arm64ItsCreateDeviceController: GICv3 ITS %u: DeviceID %u already belongs to kind %u node %u "
              "requester %x, refused for kind %u node %u requester %x",
            unit->Description->Identifier, deviceId, existing->Identity.Kind,
            existing->Identity.FirmwareNode, existing->Identity.RequesterId,
            identity->Kind, identity->FirmwareNode, identity->RequesterId);
        return OS_EEXISTS;
    }

    status = __CreateDevice(unit, deviceId, identity, doorbellAddress, &device);
    if (status != OS_EOK) {
        MutexUnlock(&g_itsDeviceMutex);
        return status;
    }

    // The record goes into the unit's list only once the controller exists,
    // so a failed registration leaves nothing behind.
    backend.Context = device;
    status = InterruptMessageControllerCreate(identity, &backend, idOut);
    if (status != OS_EOK) {
        MutexUnlock(&g_itsDeviceMutex);
        ERROR("Arm64ItsCreateDeviceController: GICv3 ITS %u: registering DeviceID %u as kind %u node %u "
              "requester %x failed: %u",
            unit->Description->Identifier, deviceId, identity->Kind, identity->FirmwareNode,
            identity->RequesterId, status);
        kfree(device);
        return status;
    }

    device->Link = unit->Devices;
    unit->Devices = device;
    MutexUnlock(&g_itsDeviceMutex);
    return OS_EOK;
}
