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
 * SDHCI module: module lifecycle, device registration, the list of
 * controllers, the interrupt event, teardown with its cleanup list, and the
 * ctt_driver handlers.
 *
 * Each device that deviced registers gets one controller and one card slot.
 * deviced registers PCI hosts (BusDevice_t) and platform hosts from the device
 * tree (PlatformDevice_t). Setup (__StartDevice) follows the numbered "SD
 * card initialization" sequence of docs/sdhci-driver-design.md. The steps
 * below go by name, so they cannot be mixed up with the step numbers of that
 * document:
 * - Host setup, by the kind of device: SDHCIPciSetup (pci.h) gives a PCI
 *   host the standard variant and the PCI board hooks. SDHCIPlatformSetup
 *   (platform.h) chooses the controller variant of a platform host by
 *   compatible, reads the SD configuration, leaves a host alone that is not
 *   a memory slot, and takes the card supplies over from DevicePrepare.
 * - Worker setup: SDHCIWorkerInitialize, so work can be scheduled from the
 *   controller start on. The worker loop starts later.
 * - Controller prepare: SDHCIControllerPrepare does DevicePrepare, register
 *   mapping, version and capability checks, full reset, DMA context and both
 *   DMA allocations.
 * - Controller start: the event descriptor, then SDHCIControllerStart. It
 *   registers the interrupt while the device still cannot access memory, and
 *   then calls DeviceStart, which enables bus mastering on PCI.
 * - Slot start: SDHCIWorkerStart, then the SD slot (sd/slot.h) is created
 *   and started. From then on the slot owns the card's whole life on the
 *   worker: it finds the card, sets it up, publishes it as a disk through
 *   the storage adapter, sets it up again after errors, and takes the disk
 *   away on removal or when the host fails. Card power, signal voltage and
 *   the 400 kHz initialization clock are part of card setup.
 * The slot calls back into this module through the two members of
 * g_slotCallbacks: when the host has failed (only logged here), and when the
 * slot has stopped (passed on to the device's Teardown, sd/teardown.h). The
 * slot puts its disk on the card layer's disk list itself (sd/disks.h), and
 * the ctt_storage handlers that filed calls live there too. This module
 * only prepares that list in OnLoad and registers the ctt_storage protocol.
 *
 * Teardown runs the other way. SDSlotStop takes the disk away on the worker:
 * card setup stops, the disk leaves the disk list, the adapter stops (queued
 * requests fail once with OS_ECANCELLED), filed answers the unregister and
 * the adapter is destroyed. SDSlotTeardownStop (sd/teardown.h) asks for that
 * stop, waits for the slot's Stopped callback and destroys the slot. Then
 * teardown stops the worker and releases the controller with
 * SDHCIControllerDestroy: host reset, card supply off on a platform host
 * whose card setup switched it, interrupt, DMA memory, registers and
 * DeviceStop, which also releases the supplies and clocks deviced reserved
 * for a platform host. A device whose teardown does not finish stays on a
 * cleanup list, and a cleanup job retries it every __CLEANUP_INTERVAL_S, as
 * virtio-blk does. The failing step logs its own details on every try. This
 * file logs the outcome of a teardown only when it changes
 * (__NoteTeardownOutcome), so a device that waits does not add a line per
 * pass. sd/teardown.h holds the rules for the slot's part:
 * - Only the first teardown of a device waits for the slot, at most 45 s.
 *   Later passes only check whether the slot has stopped since. So a slot
 *   that is slow to stop does not hold g_lock for 45 s on every pass, and
 *   __RegisterDevice is not blocked behind it.
 * - A slot that keeps memory the controller may still use (an adapter after
 *   a chunk without stop proof, see SDStorageStop) is never destroyed. Its
 *   device is then kept for good: it stays on the cleanup list with its
 *   controller and its DMA memory, so OnEvent still finds it and unload
 *   still reports it, but the cleanup pass no longer tries it
 *   (SDSlotTeardownIsKept).
 *
 * Locking:
 * - g_lock serializes registration, unregistration, cleanup and unload.
 *   These calls wait for deviced and for the worker, and can hold the lock
 *   for a long time. Nothing on the worker takes it.
 * - g_eventLock protects which devices are in g_devices and
 *   g_cleanupDevices, and each device's Event and List, for OnEvent. It is
 *   never held across a call that waits for another process or for the
 *   worker. The interrupt event of a controller must always reach the
 *   worker, also while a teardown holds g_lock and waits for the worker,
 *   which needs that interrupt. Lists, Event and List only change while
 *   both locks are held, so a job that holds g_lock may read them without
 *   g_eventLock.
 * - The disk list has its own lock (sd/disks.h). Nothing in this module
 *   takes it.
 * - Teardown.Lock of each device guards where the slot's stop stands. The
 *   slot's Stopped callback writes it on the worker, and the teardown, which
 *   holds g_lock, reads it and waits for it (sd/teardown.h).
 */

#define __TRACE
#include <ctt_driver_service_server.h>
#include <ctt_storage_service_server.h>
#include <ddk/convert.h>
#include <ddk/devices/platform.h>
#include <ddk/interrupts/pci.h>
#include <ddk/time.h>
#include <ddk/utils.h>
#include <ds/list.h>
#include <errno.h>
#include <event.h>
#include <internal/_utils.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <stdlib.h>

#include "../sd/disks.h"
#include "../sd/teardown.h"
#include "controller.h"
#include "interrupt.h"
#include "pci.h"
#include "platform.h"
#include "worker.h"

extern gracht_server_t* __crt_get_module_server(void);
extern int              __crt_get_server_iod(void);

// Time between two passes of the cleanup job over failed teardowns.
#define __CLEANUP_INTERVAL_S 1

/**
 * Where the interrupt event descriptor of a device stands.
 */
enum __EventState {
    // No descriptor exists. EventDescriptor is -1.
    __EventClosed,
    // The descriptor exists and is not in the module's I/O set. Teardown
    // closes it.
    __EventOpen,
    // The descriptor is in the module's I/O set, so OnEvent can be called for
    // it. Teardown removes it from the set and closes it.
    __EventInIoSet
};

/**
 * Whether the worker loop of a device runs. While it does, teardown stops
 * the card slot and then the worker before the controller is destroyed,
 * because only the worker can finish the slot.
 */
enum __WorkerState {
    // SDHCIWorkerStart has not succeeded, or SDHCIWorkerStop has finished.
    __WorkerNotRunning,
    // SDHCIWorkerStart succeeded and SDHCIWorkerStop has not finished yet.
    __WorkerRunning
};

/**
 * Which list holds a device. A device is in exactly one of them from
 * __AddDevice until __FreeDeviceState.
 */
enum __DeviceList {
    // g_devices: registered, and no teardown has failed.
    __InDeviceList,
    // g_cleanupDevices: a teardown did not finish, and the cleanup job tries
    // it again.
    __InCleanupList
};

/**
 * @brief One registered SDHCI device: its controller, its card slot and
 * where the stop of that slot stands.
 *
 * Header is keyed by the deviced device ID. Teardown has its own lock (see
 * sd/teardown.h). OnEvent reads Event, EventDescriptor, Description and
 * Controller while it holds only g_eventLock: Event changes under
 * g_eventLock, the descriptor is set before Event becomes __EventInIoSet and
 * closed only after the device has left both lists, and OnEvent uses the
 * controller only through SDHCIInterruptDeferred, which any job may call.
 * List changes under g_eventLock too. Everything else is used under g_lock
 * only.
 */
struct __SdhciDevice {
    element_t            Header;
    // Converted device descriptor: a BusDevice_t for a PCI host, a
    // PlatformDevice_t for a platform host.
    Device_t*            Description;
    SDHCIController_t    Controller;
    // Platform state of a platform host. Unused for a PCI host.
    SDHCIPlatform_t      Platform;
    // Event descriptor the fast handler signals. -1 while none exists.
    int                  EventDescriptor;
    enum __EventState    Event;
    enum __WorkerState   Worker;
    enum __DeviceList    List;
    // Result of the last teardown try, OS_EOK before the first. Only a
    // change is logged, see __NoteTeardownOutcome.
    oserr_t              TeardownStatus;
    // The card slot. NULL before it is created and after it is destroyed.
    SDSlot_t*            Slot;
    // Where the stop of Slot stands. Prepared before Slot is created.
    SDSlotTeardown_t     Teardown;
};

static list_t            g_devices = LIST_INIT;
static list_t            g_cleanupDevices = LIST_INIT;
static struct usched_mtx g_lock;
static struct usched_mtx g_eventLock;
static uuid_t            g_cleanupJob = UUID_INVALID;

static void
__FreeDescription(
    _In_ Device_t* description)
{
    // from_sys_device copies every identification string, for bus and for
    // platform devices alike. Both start with Device_t.
    free(description->Identification.Description);
    free(description->Identification.Manufacturer);
    free(description->Identification.Product);
    free(description->Identification.Revision);
    free(description->Identification.Serial);
    free(description);
}

static struct __SdhciDevice*
__FindByEvent(
    _In_ int eventDescriptor)
{
    element_t* element;

    // g_eventLock must be held. A device keeps its event descriptor while it
    // waits on the cleanup list, so both lists are searched.
    _foreach(element, &g_devices) {
        struct __SdhciDevice* device = element->value;
        if (device->Event == __EventInIoSet && device->EventDescriptor == eventDescriptor) {
            return device;
        }
    }
    _foreach(element, &g_cleanupDevices) {
        struct __SdhciDevice* device = element->value;
        if (device->Event == __EventInIoSet && device->EventDescriptor == eventDescriptor) {
            return device;
        }
    }
    return NULL;
}

static void
__AddDevice(
    _In_ struct __SdhciDevice* device)
{
    usched_mtx_lock(&g_eventLock);
    list_append(&g_devices, &device->Header);
    usched_mtx_unlock(&g_eventLock);
}

static void
__SetEventState(
    _In_ struct __SdhciDevice* device,
    _In_ enum __EventState     state)
{
    usched_mtx_lock(&g_eventLock);
    device->Event = state;
    usched_mtx_unlock(&g_eventLock);
}

static void
__MoveToCleanup(
    _In_ struct __SdhciDevice* device)
{
    // Both list changes happen under one hold of g_eventLock, so OnEvent
    // always finds the device in one of the lists.
    if (device->List == __InCleanupList) {
        return;
    }
    usched_mtx_lock(&g_eventLock);
    list_remove(&g_devices, &device->Header);
    list_append(&g_cleanupDevices, &device->Header);
    device->List = __InCleanupList;
    usched_mtx_unlock(&g_eventLock);
}

static void
__RemoveFromList(
    _In_ struct __SdhciDevice* device)
{
    usched_mtx_lock(&g_eventLock);
    list_remove(device->List == __InCleanupList ? &g_cleanupDevices : &g_devices, &device->Header);
    usched_mtx_unlock(&g_eventLock);
}

/////////////////////////////////////////////////////////////////////////////
// Slot callbacks. Both run on the worker of the device.

// The slot has logged the failure and takes the disk away, if it has one.
// This includes card setup that failed in a host operation such as SetBus.
// The slot then tries one host reset, except when the host fails again after
// a reset that worked, before any card has become ready (see HostFailed in
// slot.h). If the adapter keeps memory,
// the Stopped callback says so at teardown, and the device then stays on the
// cleanup list.
static void
__OnHostFailed(
    _In_ SDSlot_t* slot,
    _In_ void*     context)
{
    struct __SdhciDevice* device = context;
    (void)slot;

    // The slot's own lines say whether a reset follows.
    ERROR("SDHCI %u: the host failed and takes no more requests", device->Description->Id);
}

static void
__OnSlotStopped(
    _In_ SDSlot_t* slot,
    _In_ oserr_t   status,
    _In_ void*     context)
{
    struct __SdhciDevice* device = context;
    (void)slot;

    SDSlotTeardownOnStopped(&device->Teardown, status);
}

static const SDSlotCallbacks_t g_slotCallbacks = {
    .HostFailed = __OnHostFailed,
    .Stopped = __OnSlotStopped
};

/////////////////////////////////////////////////////////////////////////////
// Teardown, from a job other than the worker.

static oserr_t
__StopSlotAndWorker(
    _In_ struct __SdhciDevice* device)
{
    oserr_t status;

    if (device->Worker == __WorkerNotRunning) {
        return OS_EOK;
    }

    // The slot, the adapter and the controller memory they use must be done
    // with before the worker stops, because only the worker can finish them.
    // A slot that is late or kept for good keeps the worker too.
    status = SDSlotTeardownStop(&device->Teardown, &device->Slot);
    if (status != OS_EOK) {
        return status;
    }

    status = SDHCIWorkerStop(&device->Controller);
    if (status != OS_EOK) {
        return status;
    }
    device->Worker = __WorkerNotRunning;
    return OS_EOK;
}

static void
__NoteTeardownOutcome(
    _In_ struct __SdhciDevice* device,
    _In_ oserr_t               status)
{
    oserr_t previous = device->TeardownStatus;

    // The cleanup job tries a failed teardown again every
    // __CLEANUP_INTERVAL_S. The failing step logs its details itself, so
    // this line comes only when the outcome changes: at the first failure,
    // when a later try fails another way, and when a try finally succeeds.
    device->TeardownStatus = status;
    if (status == previous) {
        return;
    }
    if (status != OS_EOK) {
        ERROR("SDHCI %u: teardown did not finish: %u, the cleanup job tries again every %u s",
            device->Description->Id, status, __CLEANUP_INTERVAL_S);
        return;
    }
    NOTICE("SDHCI %u: teardown finished on a later try", device->Description->Id);
}

static oserr_t
__RunTeardown(
    _In_ struct __SdhciDevice* device)
{
    oserr_t status;

    // Each step returns at once when it has nothing left to do, so a retry
    // continues where the last try stopped. SDHCIControllerDestroy resets
    // the host, then destroys the interrupt object, which waits for a
    // running fast handler. Only after that may the event descriptor go.
    status = __StopSlotAndWorker(device);
    if (status != OS_EOK) {
        __NoteTeardownOutcome(device, status);
        return status;
    }

    status = SDHCIControllerDestroy(&device->Controller);
    __NoteTeardownOutcome(device, status);
    return status;
}

static void
__FreeDeviceState(
    _In_ struct __SdhciDevice* device)
{
    int result;

    // Order: leave the I/O set, leave the lists, close the descriptor. An
    // event read from the set before the removal then still finds the
    // device, and a closed descriptor number is never read. The removal
    // passes an event too, which ioset_ctrl accepts in every version (older
    // ones rejected NULL for removal as well).
    if (device->Event == __EventInIoSet) {
        result = ioset_ctrl(
            gracht_server_get_aio_handle(__crt_get_module_server()),
            IOSET_DEL,
            device->EventDescriptor,
            &(struct ioset_event) {
                .data.iod = device->EventDescriptor,
                .events = IOSETSYN
            }
        );
        if (result) {
            WARNING("SDHCI %u: removing the event descriptor from the I/O set failed: %i",
                device->Description->Id, result);
        }
    }
    __RemoveFromList(device);

    if (device->Event != __EventClosed) {
        result = close(device->EventDescriptor);
        if (result) {
            WARNING("SDHCI %u: closing the event descriptor failed: %i", device->Description->Id, result);
        }
    }
    TRACE("SDHCI %u: device released", device->Description->Id);
    __FreeDescription(device->Description);
    free(device);
}

static oserr_t
__TearDownDevice(
    _In_ struct __SdhciDevice* device)
{
    oserr_t status;

    // g_lock must be held, and the device must be in one of the lists. A
    // teardown that does not finish leaves the device on the cleanup list.
    status = __RunTeardown(device);
    if (status != OS_EOK) {
        __MoveToCleanup(device);
        return status;
    }
    __FreeDeviceState(device);
    return OS_EOK;
}

static void
__RetryCleanup(void)
{
    size_t                count = g_cleanupDevices.count;
    struct __SdhciDevice* device;

    // g_lock must be held. Each device is tried once per pass, except a
    // device that is kept for good, which is not tried at all. A device that
    // stays on the list is moved to the back for the next one.
    while (count-- != 0 && g_cleanupDevices.head != NULL) {
        device = g_cleanupDevices.head->value;
        if (!SDSlotTeardownIsKept(&device->Teardown) && __RunTeardown(device) == OS_EOK) {
            __FreeDeviceState(device);
            continue;
        }
        usched_mtx_lock(&g_eventLock);
        list_remove(&g_cleanupDevices, &device->Header);
        list_append(&g_cleanupDevices, &device->Header);
        usched_mtx_unlock(&g_eventLock);
    }
}

static void
__CleanupJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)argument;

    while (!usched_is_cancelled(cancellationToken)) {
        // The sleep fails only when the UTC clock cannot be read. The passes
        // then run back to back until the clock works again.
        if (usched_job_sleep_us((uint64_t)__CLEANUP_INTERVAL_S * USEC_PER_SEC) != 0) {
            WARNING_ONCE(sdhci_cleanup_sleep, "SDHCI: the cleanup job could not sleep: errno %i", errno);
        }

        usched_mtx_lock(&g_lock);
        __RetryCleanup();
        usched_mtx_unlock(&g_lock);
    }
}

/////////////////////////////////////////////////////////////////////////////
// Device setup.

static oserr_t
__CreateEvent(
    _In_ struct __SdhciDevice* device)
{
    int nonBlocking = 1;
    int result;

    device->EventDescriptor = eventd(0, EVT_RESET_EVENT);
    if (device->EventDescriptor < 0) {
        ERROR("SDHCI %u: creating the interrupt event descriptor failed", device->Description->Id);
        return OS_EUNKNOWN;
    }
    __SetEventState(device, __EventOpen);

    // OnEvent reads the descriptor while it holds g_eventLock, so the read
    // must never wait for a signal.
    result = ioctl(device->EventDescriptor, FIONBIO, &nonBlocking);
    if (result) {
        ERROR("SDHCI %u: making the event descriptor non-blocking failed: %i",
            device->Description->Id, result);
        return OS_EUNKNOWN;
    }

    // OnEvent matches on the state, so it is set before the descriptor joins
    // the I/O set. The first event then always finds the device.
    __SetEventState(device, __EventInIoSet);
    result = ioset_ctrl(
        gracht_server_get_aio_handle(__crt_get_module_server()),
        IOSET_ADD,
        device->EventDescriptor,
        &(struct ioset_event) {
            .data.iod = device->EventDescriptor,
            .events = IOSETSYN
        }
    );
    if (result) {
        ERROR("SDHCI %u: adding the event descriptor to the I/O set failed: %i",
            device->Description->Id, result);
        __SetEventState(device, __EventOpen);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static const char*
__InterruptKindName(
    _In_ const DeviceInterrupt_t* object)
{
    // A platform host has no PCI mode. It uses its firmware source, on a line
    // the Raspberry Pi 4 slot shares with the Wi-Fi host.
    if (!object->IsPci) {
        return "shared platform";
    }
    switch (DeviceInterruptGetPciMode(object)) {
        case INTERRUPT_STRATEGY_MSIX: return "MSI-X";
        case INTERRUPT_STRATEGY_MSI:  return "MSI";
        case INTERRUPT_STRATEGY_INTx: return "INTx";
        default:                      return "unknown";
    }
}

static void
__LogHostReady(
    _In_ struct __SdhciDevice* device)
{
    const SDHCIController_t* controller = &device->Controller;

    // A summary of each host, the facts bring-up needs to compare a host
    // against its documentation. The system log cuts messages at about 128
    // characters, so it takes two lines. The raw registers come first.
    NOTICE("SDHCI %u: host version 0x%04x, capabilities 0x%08x 0x%08x, base clock %u Hz",
        device->Description->Id, controller->RawCapabilities.Version,
        controller->RawCapabilities.Capabilities, controller->RawCapabilities.Capabilities1,
        controller->Capabilities.BaseClockHz);
    NOTICE("SDHCI %u: host ready, %s slot, card clock %u to %u Hz, ADMA2 %s with %u entries, %s interrupt",
        device->Description->Id,
        (controller->Host.Limits.Flags & SD_HOST_FLAG_REMOVABLE) != 0 ? "removable" : "embedded",
        controller->Host.Limits.MinimumClockHz, controller->Host.Limits.MaximumClockHz,
        controller->Dma.Format == SDHCIAdmaFormat64 ? "64-bit" : "32-bit", controller->Dma.Table.Capacity,
        __InterruptKindName(&controller->Interrupt.Object));
}

static bool
__IsPciDevice(
    _In_ const Device_t* device)
{
    return device->Length == sizeof(BusDevice_t) && ((const BusDevice_t*)device)->Type == BusTypePci;
}

static oserr_t
__StartDevice(
    _In_ struct __SdhciDevice* device)
{
    const SDHCIVariant_t* variant = NULL;
    const SDHCIBoard_t*   board = NULL;
    SDSlotParameters_t    slotParameters = { 0 };
    oserr_t               status;

    // The kind of device decides the variant and the board hooks. A platform
    // host also gets its SD configuration and its supplies first
    // (platform.h), and a host that is not a memory slot stops there.
    // SDHCIPlatformSetup has logged why.
    if (__IsPciDevice(device->Description)) {
        status = SDHCIPciSetup(device->Description, &variant, &board);
    } else {
        status = SDHCIPlatformSetup(
            &device->Platform,
            device->Description,
            &device->Controller,
            &variant,
            &board
        );
    }
    if (status != OS_EOK) {
        return status;
    }

    // The worker takes scheduled work from the controller start on. Its loop
    // starts after the controller is started, and it is stopped before the
    // controller is destroyed (__StopSlotAndWorker).
    SDHCIWorkerInitialize(&device->Controller.Worker);
    status = SDHCIControllerPrepare(&device->Controller, device->Description, variant, board);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: preparing the controller failed: %u", device->Description->Id, status);
        return status;
    }

    // SDHCIControllerStart registers the interrupt before DeviceStart, so the
    // event descriptor it signals must exist first.
    status = __CreateEvent(device);
    if (status != OS_EOK) {
        return status;
    }
    status = SDHCIControllerStart(&device->Controller, device->EventDescriptor);
    if (status != OS_EOK) {
        return status;
    }
    __LogHostReady(device);

    // Slot start (see the top of this file). The slot runs on the worker, as
    // every card layer call must.
    status = SDHCIWorkerStart(&device->Controller);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: starting the worker failed: %u", device->Description->Id, status);
        return status;
    }
    device->Worker = __WorkerRunning;

    slotParameters.LogId = device->Description->Id;
    slotParameters.DriverId = GetNativeHandle(__crt_get_server_iod());
    slotParameters.Callbacks = &g_slotCallbacks;
    slotParameters.Context = device;
    status = SDSlotCreate(&device->Controller.Host, &slotParameters, &device->Slot);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: creating the card slot failed: %u", device->Description->Id, status);
        device->Slot = NULL;
        return status;
    }
    status = SDSlotStart(device->Slot);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: starting the card slot failed: %u", device->Description->Id, status);
    }
    return status;
}

static struct __SdhciDevice*
__CreateDevice(
    _In_ Device_t* description)
{
    struct __SdhciDevice* device;

    // calloc zeroes the controller, which the engine requires before first
    // use.
    device = calloc(1, sizeof(struct __SdhciDevice));
    if (device == NULL) {
        return NULL;
    }
    ELEMENT_INIT(&device->Header, (void*)(uintptr_t)description->Id, device);
    device->Description = description;
    device->EventDescriptor = -1;
    device->Event = __EventClosed;
    device->Worker = __WorkerNotRunning;
    device->List = __InDeviceList;
    device->TeardownStatus = OS_EOK;
    SDSlotTeardownInitialize(&device->Teardown, description->Id);
    return device;
}

static void
__RegisterDevice(
    _In_ const struct sys_device* description)
{
    struct __SdhciDevice* device;
    Device_t*             base;
    uuid_t                deviceId;
    oserr_t               status;
    oserr_t               teardownStatus;

    // g_lock must be held. A failed teardown may still hold resources of a
    // device that deviced registers again, so retry the cleanup first.
    __RetryCleanup();

    // PCI hosts arrive as bus devices and platform hosts as platform
    // devices. Both descriptors start with Device_t, so __FreeDescription
    // releases either completely.
    if (description->content_type != SYS_DEVICE_CONTENT_BUS &&
        description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR("SDHCI: device of content type %u is neither a PCI nor a platform host",
            (unsigned int)description->content_type);
        return;
    }
    base = from_sys_device(description);
    if (base == NULL) {
        ERROR("SDHCI: converting the registered device failed");
        return;
    }
    if (!__IsPciDevice(base) && !SDHCIPlatformIsDevice(base)) {
        ERROR("SDHCI %u: device is neither a PCI host nor a valid platform device", base->Id);
        __FreeDescription(base);
        return;
    }

    if (list_find_value(&g_devices, (void*)(uintptr_t)base->Id) != NULL ||
        list_find_value(&g_cleanupDevices, (void*)(uintptr_t)base->Id) != NULL) {
        WARNING("SDHCI %u: device is already registered or waits for cleanup", base->Id);
        __FreeDescription(base);
        return;
    }

    device = __CreateDevice(base);
    if (device == NULL) {
        ERROR("SDHCI %u: allocating the device state failed", base->Id);
        __FreeDescription(base);
        return;
    }
    if (__IsPciDevice(base)) {
        const BusDevice_t* busDevice = (const BusDevice_t*)base;
        TRACE("SDHCI %u: registered PCI device %04x:%04x at %u:%u:%u.%u", base->Id,
            base->VendorId, base->ProductId, busDevice->Segment, busDevice->Bus,
            busDevice->Slot, busDevice->Function);
    } else {
        NOTICE("SDHCI %u: registered platform device \"%s\", firmware node %u", base->Id,
            ((const PlatformDevice_t*)base)->Compatibles, ((const PlatformDevice_t*)base)->FirmwareNode);
    }

    // The device goes into the list before its event descriptor exists, so
    // OnEvent finds it for every event it can signal. A successful teardown
    // frees the descriptor, so the ID is kept for the log line.
    deviceId = base->Id;
    __AddDevice(device);
    status = __StartDevice(device);
    if (status == OS_EOK) {
        return;
    }

    // __StartDevice has logged the step that failed. A teardown that does
    // not finish has logged its outcome too (__NoteTeardownOutcome), and the
    // device then waits on the cleanup list.
    teardownStatus = __TearDownDevice(device);
    if (teardownStatus != OS_EOK) {
        TRACE("SDHCI %u: setup failed with %u, the cleanup job finishes its teardown", deviceId, status);
        return;
    }
    TRACE("SDHCI %u: setup failed with %u, the device is released", deviceId, status);
}

static oserr_t
__UnregisterDevice(
    _In_ uuid_t deviceId)
{
    struct __SdhciDevice* device;

    // g_lock must be held.
    device = list_find_value(&g_devices, (void*)(uintptr_t)deviceId);
    if (device == NULL) {
        device = list_find_value(&g_cleanupDevices, (void*)(uintptr_t)deviceId);
        if (device == NULL) {
            return OS_ENOENT;
        }
    }
    TRACE("SDHCI %u: unregistering", deviceId);
    return __TearDownDevice(device);
}

/////////////////////////////////////////////////////////////////////////////
// Module entry points and IPC handlers.

oserr_t
OnLoad(void)
{
    int result;

    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_eventLock, USCHED_MUTEX_PLAIN);
    SDDisksInitialize();

    // deviced uses the driver protocol to register and control devices.
    // filed uses the storage protocol for stat queries and transfers. Its
    // handlers are in the card layer (sd/disks.c).
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result) {
        ERROR("SDHCI: registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_storage_server_protocol);
    if (result) {
        ERROR("SDHCI: registering the storage protocol failed: %i", result);
        return OS_EUNKNOWN;
    }

    g_cleanupJob = usched_job_queue(__CleanupJob, NULL);
    if (g_cleanupJob == UUID_INVALID) {
        ERROR("SDHCI: queueing the cleanup job failed");
        return OS_EOOM;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
    struct __SdhciDevice* device;
    element_t*            element;
    int                   exitCode;

    // The exit code is not used. A place for it is still passed, because
    // older versions of usched_job_join always stored it.
    if (g_cleanupJob != UUID_INVALID) {
        // A job that was not asked to end would never be joined.
        if (usched_job_cancel(g_cleanupJob) != 0) {
            ERROR("SDHCI: cancelling the cleanup job failed: errno %i", errno);
            return;
        }
        if (usched_job_join(g_cleanupJob, &exitCode) != 0) {
            ERROR("SDHCI: waiting for the cleanup job to end failed");
            return;
        }
        g_cleanupJob = UUID_INVALID;
    }

    // Each device in g_devices gets one teardown. __RetryCleanup then tries
    // every device on the cleanup list once more, so a device that has just
    // failed its first teardown gets a second try. That try does not wait
    // for the slot again, and a device kept for good is not tried. A device
    // whose teardown fails keeps its DMA memory, because the host may still
    // access it. A failed teardown moves the device to the cleanup list and
    // has logged its outcome, and the list is reported below.
    usched_mtx_lock(&g_lock);
    while (g_devices.head != NULL) {
        device = g_devices.head->value;
        if (__TearDownDevice(device) != OS_EOK) {
            TRACE("SDHCI %u: teardown at unload did not finish", device->Description->Id);
        }
    }
    __RetryCleanup();
    _foreach(element, &g_cleanupDevices) {
        device = element->value;
        ERROR("SDHCI %u: teardown did not finish, the device keeps its resources", device->Description->Id);
    }
    usched_mtx_unlock(&g_lock);
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    struct __SdhciDevice* device;
    unsigned int          signal;
    int                   raised = 0;

    if (event == NULL || !(event->events & IOSETSYN)) {
        return OS_ENOENT;
    }

    // The interrupt event goes to the controller's deferred path. Every
    // other event belongs to the IPC server, which would treat an interrupt
    // descriptor as an IPC link, so ours must never reach it.
    usched_mtx_lock(&g_eventLock);
    device = __FindByEvent(event->data.iod);
    if (device == NULL) {
        usched_mtx_unlock(&g_eventLock);
        return OS_ENOENT;
    }

    // Take the counter before taking the saved status, so a signal that
    // arrives meanwhile raises a new event instead of being lost.
    //
    // The counter is either 0 or 1. A signal that raises it to 1 marks the
    // descriptor in the I/O set, and a signal that finds it at 1 merges into
    // it without a mark. A fast handler on another core can raise the counter
    // just before this read and mark the set just after it. This event then
    // takes that counter and passes on the status bits, and the event that
    // the late mark queues finds the counter at 0 with nothing left to do.
    // That is normal, so the counter is checked first (FIONREAD) and read
    // only when it is raised. The descriptor is non-blocking, so the read
    // never waits. Only OnEvent takes the counter, under g_eventLock, so a
    // raised counter can always be read and a failed read is a fault. libc
    // does not set errno when this read fails, so errno is cleared first to
    // keep an old value out of the log.
    if (ioctl(device->EventDescriptor, FIONREAD, &raised)) {
        WARNING("SDHCI %u: querying the interrupt event failed: %i", device->Description->Id, errno);
    } else if (raised > 0) {
        errno = 0;
        if (read(device->EventDescriptor, &signal, sizeof(signal)) != sizeof(signal)) {
            WARNING("SDHCI %u: taking the raised interrupt event failed: %i", device->Description->Id, errno);
        }
    } else {
        TRACE("SDHCI %u: interrupt event was taken with an earlier event", device->Description->Id);
    }

    // Always pass the saved status on, also when the counter was taken
    // earlier or could not be read. The fast handler stores its bits before
    // it signals, so this never drops an interrupt.
    SDHCIInterruptDeferred(&device->Controller);
    usched_mtx_unlock(&g_eventLock);
    return OS_EOK;
}

oserr_t
OnUnregister(
    _In_ Device_t* device)
{
    oserr_t status;

    usched_mtx_lock(&g_lock);
    status = __UnregisterDevice(device->Id);
    usched_mtx_unlock(&g_lock);
    return status;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* device)
{
    (void)message;

    usched_mtx_lock(&g_lock);
    __RegisterDevice(device);
    usched_mtx_unlock(&g_lock);
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    // Like AHCI, virtio-blk and MSD, nothing is published here. filed learns
    // of each disk through sys_storage register, with the storage device ID
    // that the ctt_storage calls use. deviceId is the deviced ID of the host.
    (void)message;
    (void)deviceId;
}

void
ctt_driver_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         data,
    _In_ const uint32_t         count)
{
    int result;

    (void)deviceId;
    (void)request;
    (void)data;
    (void)count;
    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
    if (result) {
        WARNING("SDHCI: answering a driver ioctl failed: %i", result);
    }
}

// The DDK's device client calls these for deviced events. The driver does
// not subscribe to any, so both are empty, as in virtio-blk.
void sys_device_event_protocol_device_invocation(void) { }
void sys_device_event_device_update_invocation(void) { }
