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
 * The device operations of a platform device, which the device manager calls
 * for each request to the device. __PlatformControl marks the device busy,
 * runs the request without the bus lock (see the locking rule in
 * dependency/consumer/consumer.h) and sorts it to the file that handles it:
 * display.c or interrupts.c in this folder, or DmConsumerRequest of the
 * dependency layer (dependency/consumer/requests.c) for every request that
 * reaches the device's dependencies or reads its firmware node, with the rules
 * of this bus (prepare.c). The device's resources are answered here.
 * __PlatformDriverLost has the dependency layer undo what a driver left behind
 * when its process ended. PlatformBusPublish (lifecycle/bus.c) registers every
 * device with these operations.
 */

#include <ddk/utils.h>
#include <core/io.h>

#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>

#include <bus/platform/records.h>
#include <bus/platform/requests/device.h>
#include <bus/platform/requests/display.h>
#include <bus/platform/requests/dma.h>
#include <bus/platform/requests/interrupts.h>
#include <bus/platform/requests/prepare.h>

static oserr_t
__PlatformAddReference(
    _In_ void* context)
{
    struct PlatformEntry* entry = context;
    struct PlatformBus*   bus = entry->Bus;
    oserr_t               status = OS_EOK;

    // References keep the saved records and I/O handles available to drivers.
    // Hold the lock while checking removal and updating the count, so removal
    // cannot start between these two operations.
    usched_mtx_lock(&bus->Lock);
    if (bus->State == PlatformBusRemoving) {
        // Reject new references once removal starts, since the saved records
        // may be destroyed.
        TRACE("__PlatformAddReference: node %u bus %u is being removed",
              entry->Firmware.FirmwareNode, bus->DeviceId);
        status = OS_EBUSY;
    } else {
        atomic_fetch_add(&bus->References, 1);
    }
    usched_mtx_unlock(&bus->Lock);
    return status;
}

// Steps:
// 1. Mark the device busy, as a request does, so the release can change it
//    without the bus lock while bus removal sees it as in use.
// 2. End its controller, so no more requests go to its driver.
// 3. Release what a driver that never called DeviceStop left prepared. That
//    may send requests to controller drivers, so no lock is held for it.
// 4. Mark the device idle again.
static void
__PlatformRelease(
    _In_ void* context)
{
    struct PlatformEntry*         entry = context;
    struct PlatformBus*           bus = entry->Bus;
    struct DmConsumerRequestRules rules;
    oserr_t                       status;

    // The registry calls this only after every request of the device has
    // returned, and a request marks the device idle before it returns.
    usched_mtx_lock(&bus->Lock);
    if (DmConsumerIsBusy(&entry->Consumer)) {
        ERROR("__PlatformRelease: node %u is released while a request runs",
              entry->Firmware.FirmwareNode);
    }
    usched_mtx_unlock(&bus->Lock);

    // A device leaves the registry also while its bus is being removed, so the
    // bus is not asked and the release is never refused.
    status = DmConsumerRequestBegin(&entry->Consumer, &bus->Lock, &bus->Idle, NULL, NULL);
    if (status != OS_EOK) {
        ERROR("__PlatformRelease: node %u could not be marked busy (%u)", entry->Firmware.FirmwareNode, status);
    } else {
        DmDependencyLock();
        DmControllerEnd(&entry->Consumer);
        DmDependencyUnlock();
        PlatformRequestRules(entry, &rules);
        DmConsumerPreparationEnd(&entry->Consumer, &rules.Stage);
        DmConsumerRequestEnd(&entry->Consumer, &bus->Lock, &bus->Idle);
    }

    // Saved IDs and I/O handles stay with the bus until PlatformBusDestroy succeeds.
    atomic_fetch_sub(&bus->References, 1);
}

// DriverLost: the process of the device's driver has ended. The dependency
// layer undoes what that driver set up, with the rules of this bus
// (DmConsumerDriverLost), and logs what it could not undo. The device stays
// registered with its I/O handles.
static void
__PlatformDriverLost(
    _In_ void* context)
{
    struct PlatformEntry*         entry = context;
    struct DmConsumerRequestRules rules;

    PlatformRequestRules(entry, &rules);
    DmConsumerDriverLost(&entry->Consumer, &rules);
}

// Creates the memory handles of the device's register ranges and copies
// the resource list to buffer. Handles made before a failure stay in the
// inventory, and a later request continues from there.
static oserr_t
__PlatformResources(
    _InOut_ struct PlatformEntry* entry,
    _Out_   void*                 buffer,
    _In_    size_t                length)
{
    const struct PlatformRegister* range;
    oserr_t                        status;

    if (buffer == NULL || length != sizeof(struct DeviceResources)) {
        ERROR("__PlatformResources: node %u has invalid resources buffer %p length %zu (%u)",
              entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // A previous request may have created some or all of the memory handles.
    // Skip those ranges so repeated requests use the same handles, including
    // when an earlier request failed partway through.
    for (unsigned int i = 0; i < entry->Firmware.RegisterCount; i++) {
        if (entry->Resources.Registers[i].Id != UUID_INVALID) {
            continue;
        }

        range = &entry->Firmware.Registers[i];
        status = DmIoCreateMemory(
            &entry->Resources.Registers[i],
            range->Base,
            range->Length
        );
        if (status != OS_EOK) {
            ERROR("__PlatformResources: node %u register %u memory creation failed (%u)",
                  entry->Firmware.FirmwareNode, i, status);
            // Keep earlier handles in the inventory for retry or cleanup.
            return status;
        }
    }

    // All ranges must have handles before the resource list is returned.
    entry->Resources.Count = entry->Firmware.RegisterCount;
    *(struct DeviceResources*)buffer = entry->Resources;
    return OS_EOK;
}

// Tells the firmware driver to stop driving the display. The request goes
// through the controller layer, which takes the locks it needs and holds
// none of the dependency lock across the wait. Afterwards, controllers that
// ended and have nothing left that uses them are freed.
static oserr_t
__PlatformDisplayStop(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    const void*           buffer,
    _In_    size_t                length)
{
    oserr_t status;

    // PlatformDisplayStopFirmware logs its own failures.
    status = PlatformDisplayStopFirmware(entry, principal, buffer, length);
    DmDependencyLock();
    DmControllerCollect();
    DmDependencyUnlock();
    return status;
}

// Passes a request that the shared handler answers on to the dependency
// layer, with the rules of the platform bus: a stage change, a device reset, a
// clock rate read or minimum rate request, a supply, controller, GPIO line or
// firmware node request. DmConsumerRequest takes the dependency lock, and
// answers OS_ENOTSUPPORTED for a request it does not know.
static oserr_t
__PlatformDependencyRequest(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    enum OSIOCtlRequest   request,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    struct DmConsumerRequestRules rules;

    PlatformRequestRules(entry, &rules);
    return DmConsumerRequest(&entry->Consumer, entry->DeviceId, principal, request, buffer, length, &rules);
}

// Sorts a request to its handler. Call with the device busy and without the
// bus lock. Each handler checks its own buffer size before reading the
// contents.
static oserr_t
__PlatformRequest(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    enum OSIOCtlRequest   request,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    switch (request) {
        case OSIOCTLREQUEST_DEVICE_RESOURCES:
            return __PlatformResources(entry, buffer, length);
        case OSIOCTLREQUEST_INTERRUPT_QUERY:
            return PlatformInterruptQuery(entry, buffer, length);
        case OSIOCTLREQUEST_INTERRUPT_CONTROL:
            return PlatformInterruptControl(entry, principal, buffer, length);
        // Only this bus has the display scaler that may ask for it.
        case OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE:
            return __PlatformDisplayStop(entry, principal, buffer, length);
        // Every other request, the ones the bus does not know included.
        default:
            return __PlatformDependencyRequest(entry, principal, request, buffer, length);
    }
}

// The bus check of the request gate (DmConsumerBusCheckFn). Requests are
// refused once the bus is being removed. Called with the bus lock held.
static oserr_t
__PlatformCheckBus(
    _In_ void* context)
{
    struct PlatformEntry* entry = context;

    if (entry->Bus->State == PlatformBusRemoving) {
        TRACE("__PlatformCheckBus: node %u bus %u request rejected during removal",
              entry->Firmware.FirmwareNode, entry->Bus->DeviceId);
        return OS_EBUSY;
    }
    return OS_EOK;
}

// Runs a device request with the device marked busy and without the bus
// lock, so a request that waits for a controller driver holds up no other
// device of the bus. A second request for the same device waits until the
// first has ended. Every request of the device goes through this gate,
// including the ones that only read firmware data, so two requests of one
// device never run at the same time.
static oserr_t
__PlatformControl(
    _In_    void*               context,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    struct PlatformEntry* entry = context;
    struct PlatformBus*   bus = entry->Bus;
    oserr_t               status;

    // DmConsumerRequestBegin logs nothing for a waiting request, and
    // __PlatformCheckBus traces a refusal.
    status = DmConsumerRequestBegin(&entry->Consumer, &bus->Lock, &bus->Idle, __PlatformCheckBus, entry);
    if (status != OS_EOK) {
        return status;
    }

    status = __PlatformRequest(entry, principal, request, buffer, length);
    DmConsumerRequestEnd(&entry->Consumer, &bus->Lock, &bus->Idle);
    return status;
}

const DmDeviceBusOperations_t g_platformDeviceOperations = {
    .DescribeDma = PlatformDescribeDma,
    .PrepareDma = PlatformPrepareDma,
    .AddReference = __PlatformAddReference,
    .Release = __PlatformRelease,
    .Control = __PlatformControl,
    .DriverLost = __PlatformDriverLost
};
