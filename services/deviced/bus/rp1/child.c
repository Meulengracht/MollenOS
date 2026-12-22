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
 * The device operations of an RP1 child device, which the device manager calls
 * for each request to the child: references on the parent PCI function, the DMA
 * description and the use of DMA, interrupt queries, and the control requests
 * of the child's driver. Rp1BusPublish (publish.c) registers every child with
 * these operations. A control request marks the child busy and runs without
 * the bus lock (see the locking rule in dependency/consumer/consumer.h). The
 * interrupt requests take the bus lock again for the shared RP1 runtime.
 * __Rp1BusDriverLost undoes what a driver left behind when its process
 * ended.
 */

//#define __TRACE

#include <bus/rp1/bus.h>
#include <bus/rp1/child.h>
#include <bus/rp1/dma.h>
#include <bus/rp1/runtime.h>
#include <bus/pci/device.h>
#include <bus/pci/host.h>
#include <ddk/types/interrupt-source.h>
#include <ddk/utils.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>
#include <stdatomic.h>

static oserr_t
__Rp1BusAddReference(
    _In_ void* context)
{
    struct Rp1Child* child = context;
    struct Rp1Bus*   bus = child->Bus;
    oserr_t          status;

    // A child must be attached to a PCI device before it can be referenced.
    // Reference that device first to keep its host, attachment and firmware valid.
    if (bus->Parent == NULL) {
        WARNING("__Rp1BusAddReference: child %u has no PCI owner", child->Firmware.NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    status = PciDeviceAddReference(bus->Parent);
    if (status != OS_EOK) {
        ERROR("__Rp1BusAddReference: child %u adding parent reference failed (%u)",
              child->Firmware.NodeOffset, status);
        return status;
    }

    atomic_fetch_add(&bus->HostBusReferences, 1);
    return OS_EOK;
}

static void
__Rp1BusRelease(
    _In_ void* context)
{
    struct Rp1Child*  child = context;
    struct Rp1Bus*    bus = child->Bus;
    struct PciDevice* parent = bus->Parent;

    // The child is gone from the registry. If it worked as a controller, end
    // that now. No more requests go to its driver, and the devices that use
    // its clocks get OS_ENOTCONNECTED at once. The record stays on the child
    // until its last user has left.
    usched_mtx_lock(&bus->Lock);

    // The registry calls this only after every request of the child has
    // returned, and a request marks the child idle before it returns.
    if (DmConsumerIsBusy(&child->Consumer)) {
        ERROR("__Rp1BusRelease: child %u is released while a request runs", child->DeviceId);
    }

    DmDependencyLock();
    DmControllerEnd(&child->Consumer);
    DmDependencyUnlock();
    usched_mtx_unlock(&bus->Lock);

    // Decrease the child count before releasing the parent. Neither object may
    // be accessed afterwards. Leave the child list for attachment cleanup, since
    // the publication group may still need the saved device IDs.
    atomic_fetch_sub(&bus->HostBusReferences, 1);

    PciDeviceRelease(parent);
}

static oserr_t
__Rp1BusDescribeDma(
    _In_  void*                    context,
    _Out_ struct DmDmaDescription* description)
{
    struct Rp1Child*         child = context;
    struct PciDmaDescription configured;
    DmDmaDescription_t       result = { 0 };
    uuid_t                   hostId;
    oserr_t                  status;

    TRACE("__Rp1BusDescribeDma(child=%u)", child->Firmware.NodeOffset);
    
    // Use this child's PCI device to read the DMA map configured for its hardware.
    status = Rp1GetDmaDescription(
        child->Bus->Parent,
        child->Firmware.NodeOffset,
        &configured
    );
    if (status != OS_EOK) {
        WARNING("__Rp1BusDescribeDma: child %u DMA description unavailable (%u)",
            child->Firmware.NodeOffset, status);
        return status;
    }

    // DMA setup requires a registered host and a known cache policy.
    if (configured.Host.HostId == UUID_INVALID) {
        WARNING("__Rp1BusDescribeDma: child %u host is not registered", child->Firmware.NodeOffset);
        return OS_EBUSY;
    }

    if (configured.CachePolicy == DmDmaCacheUnknown) {
        WARNING("__Rp1BusDescribeDma: child %u cache policy is unknown", child->Firmware.NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    // The RP1 firmware ranges and parent PCI host are known before the shared
    // RP1 runtime starts. Read them here without incrementing DmaReferences or
    // preparing the Ethernet MAC.
    // Every child DMAs through the RP1 PCI function with its requester ID, so
    // the children are one recovery group named by the RP1 function's registry
    // ID. The PCI bus cannot stop that group (__PciStopDma), so a stop of it
    // keeps its leases, but it reaches no other function of the PCI host. The
    // host number in configured.Host is only for log messages.
    hostId = child->Bus->Parent->DeviceId;
    if (hostId == UUID_INVALID) {
        return OS_EBUSY;
    }

    result.HostId = hostId;
    result.AddressLimit = UINT64_MAX;
    result.CachePolicy = configured.CachePolicy;
    result.Map = configured.Map;

    *description = result;
    return OS_EOK;
}

static oserr_t
__Rp1BusPrepareDma(
    _In_  void*                    context,
    _In_  uuid_t                   principal,
    _Out_ struct DmDmaDescription* description)
{
    struct Rp1Child*   child = context;
    DmDmaDescription_t result;
    oserr_t            status;

    status = __Rp1BusDescribeDma(context, &result);
    if (status != OS_EOK) {
        WARNING("__Rp1BusPrepareDma: route for child %u failed: %u",
                child->Firmware.NodeOffset, status);
        return status;
    }

    // Hold the bus lock across the readiness check and DmaReferences increment
    // so a concurrent stop cannot shut off Ethernet clocks in between.
    usched_mtx_lock(&child->Bus->Lock);

    // A request of the child runs and may change its preparation without the
    // bus lock. DmDmaBind calls this with the DMA lock held, so it must not
    // wait for the request. The driver binds again once its request has
    // answered.
    if (DmConsumerIsBusy(&child->Consumer)) {
        TRACE("__Rp1BusPrepareDma: child %u has a request running (%u)", child->Firmware.NodeOffset, OS_EBUSY);
        usched_mtx_unlock(&child->Bus->Lock);
        return OS_EBUSY;
    }

    if (!Rp1BusAcceptsRequests(child->Bus)) {
        TRACE("__Rp1BusPrepareDma: child %u bus is not ready for DMA", child->Firmware.NodeOffset);
        usched_mtx_unlock(&child->Bus->Lock);
        return OS_EBUSY;
    }

    status = Rp1ChildRequirePrepared(child, principal);
    if (status != OS_EOK) {
        WARNING("__Rp1BusPrepareDma: child %u is not prepared for DMA: %u",
                child->Firmware.NodeOffset, status);
        usched_mtx_unlock(&child->Bus->Lock);
        return status;
    }

    if (child->Resources.DmaReferences == UINT32_MAX) {
        ERROR("__Rp1BusPrepareDma: child %u DMA reference count overflow",
              child->Firmware.NodeOffset);
        usched_mtx_unlock(&child->Bus->Lock);
        return OS_EOVERFLOW;
    }

    child->Resources.DmaReferences++;
    usched_mtx_unlock(&child->Bus->Lock);
    
    *description = result;
    return OS_EOK;
}

static void
__Rp1BusReleaseDma(
    _In_ void* context)
{
    struct Rp1Child* child = context;

    // Call once for each successful PrepareDma. Releasing the final reference
    // allows a later Ethernet stop. This call does not change hardware.
    usched_mtx_lock(&child->Bus->Lock);
    child->Resources.DmaReferences--;
    usched_mtx_unlock(&child->Bus->Lock);
}

static oserr_t
__Rp1QueryInterruptSupport(
    _In_    struct Rp1Child* child,
    _InOut_ void*            buffer,
    _In_    size_t           length)
{
    struct DeviceInterruptSourceQuery* query = buffer;
    struct DeviceInterruptSourceQuery  result = { 0 };

    // Only Index may be set on entry. Reject nonzero result fields.
    if (query == NULL || length != sizeof(*query)) {
        ERROR("__Rp1QueryInterruptSupport: device %u invalid query buffer %p or length %zu",
              child->DeviceId, buffer, length);
        return OS_EINVALPARAMS;
    }

    if (query->Kind || query->ControllerID) {
        ERROR("__Rp1QueryInterruptSupport: device %u source %u has kind %u or controller %u set",
              child->DeviceId, query->Index, query->Kind, query->ControllerID);
        return OS_EINVALPARAMS;
    }

    if (query->Line.Line || query->Line.Pin || query->Line.AcpiConform) {
        ERROR("__Rp1QueryInterruptSupport: device %u source %u has line %u, pin %u or ACPI flags %u set",
              child->DeviceId, query->Index, query->Line.Line,
              query->Line.Pin, query->Line.AcpiConform);
        return OS_EINVALPARAMS;
    }

    // Index selects an interrupt from the child's firmware description.
    // libddk uses the PCI host's message controller to configure that source.
    usched_mtx_lock(&child->Bus->Lock);

    // Until the bus is ready, return OS_EBUSY so the driver can retry the
    // query. This is a normal answer during startup. The query only reads
    // firmware data, so it keeps working while removal is prepared.
    if (!Rp1BusIsSetUp(child->Bus)) {
        usched_mtx_unlock(&child->Bus->Lock);
        TRACE("__Rp1QueryInterruptSupport: device %u source %u bus is not ready",
              child->DeviceId, query->Index);
        return OS_EBUSY;
    }

    // A driver asks for each index until the child has no more interrupts.
    // That answer is normal as well.
    if (query->Index >= child->Firmware.InterruptCount) {
        usched_mtx_unlock(&child->Bus->Lock);
        TRACE("__Rp1QueryInterruptSupport: device %u has no source %u (count %u)",
              child->DeviceId, query->Index, child->Firmware.InterruptCount);
        return OS_ENOTSUPPORTED;
    }

    result.Index = query->Index;
    result.Kind = InterruptSourceMessage;
    result.ControllerID = PciHostGetInterruptControllerId(child->Bus->Parent->Host);
    *query = result;
    usched_mtx_unlock(&child->Bus->Lock);
    return OS_EOK;
}

// Runs every request but the interrupt requests, with the child busy and
// without the bus lock, and logs a failure. OS_ENOTSUPPORTED and OS_EBUSY
// are normal answers and only traced.
static oserr_t
__Rp1ResourceRequest(
    _In_    struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    oserr_t status;

    // Resource setup and stop share the saved state of the child.
    // The busy child keeps them apart from its other requests, and the stage
    // checks take the bus lock for the DMA and interrupt users they count.
    status = Rp1ChildResourceControl(child, principal, request, buffer, length);
    if (status != OS_EOK) {
        if (status == OS_ENOTSUPPORTED || status == OS_EBUSY) {
            TRACE("__Rp1ResourceRequest: device %u resource request 0x%x unavailable (%u)",
                  child->DeviceId, request, status);
        } else {
            ERROR("__Rp1ResourceRequest: device %u resource request 0x%x failed (%u)",
                  child->DeviceId, request, status);
        }
        return status;
    }
    return OS_EOK;
}

// Checks the buffer of an interrupt source request and runs it under the
// bus lock, because the sources and the interrupt controller of the RP1
// runtime are shared by every child of the bus. The calls are short and send
// nothing to a driver. Rp1RuntimeControl logs its own failures, so only a
// trace is added here.
static oserr_t
__Rp1InterruptRequest(
    _In_    struct Rp1Child* child,
    _In_    uuid_t           principal,
    _InOut_ void*            buffer,
    _In_    size_t           length)
{
    oserr_t status;

    if (buffer == NULL || length != sizeof(struct DeviceInterruptSourceRequest)) {
        WARNING("__Rp1InterruptRequest: device %u invalid control buffer or length %zu", child->DeviceId, length);
        return OS_EINVALPARAMS;
    }

    usched_mtx_lock(&child->Bus->Lock);
    status = Rp1RuntimeControl(child, principal, buffer);
    usched_mtx_unlock(&child->Bus->Lock);
    if (status != OS_EOK) {
        TRACE("__Rp1InterruptRequest: Rp1RuntimeControl device %u, principal %u returned %u",
              child->DeviceId, principal, status);
    }
    return status;
}

// The bus check of the request gate (DmConsumerBusCheckFn). A request needs
// a runtime that has finished setup and whose stop has not started. Requests
// stay available while removal is prepared, so a driver can still stop its
// device and release its setup. Before setup a refusal is a normal answer,
// which the driver retries, so it is only traced. Called with the bus lock
// held.
static oserr_t
__Rp1CheckBus(
    _In_ void* context)
{
    struct Rp1Child* child = context;

    if (!Rp1BusIsSetUp(child->Bus)) {
        TRACE("__Rp1CheckBus: device %u bus is not set up (state %u)", child->DeviceId, child->Bus->State);
        return OS_EBUSY;
    }
    return OS_EOK;
}

// Sorts a request to its handler, with the child busy and without the bus
// lock.
static oserr_t
__Rp1BusRequest(
    _In_    struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    switch (request) {
        // The query logs its own failures.
        case OSIOCTLREQUEST_INTERRUPT_QUERY:
            return __Rp1QueryInterruptSupport(child, buffer, length);

        case OSIOCTLREQUEST_INTERRUPT_CONTROL:
            return __Rp1InterruptRequest(child, principal, buffer, length);

        // Every other request, the ones the bus does not know included.
        default:
            return __Rp1ResourceRequest(child, principal, request, buffer, length);
    }
}

// Runs a request with the child marked busy, so a request that waits for a
// controller driver holds up no other child of the bus. A second request
// for the same child waits until the first has ended. Every request of the
// child goes through this gate, so two requests of one child never run at
// the same time.
static oserr_t
__Rp1BusControl(
    _In_    void*               context,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    struct Rp1Child* child = context;
    oserr_t          status;

    TRACE("__Rp1BusControl(device=%u, principal=%u, request=0x%x, length=%zu)",
          child->DeviceId, principal, request, length);

    // __Rp1CheckBus traces a refusal.
    status = DmConsumerRequestBegin(&child->Consumer, &child->Bus->Lock, &child->Bus->Idle, __Rp1CheckBus, child);
    if (status != OS_EOK) {
        return status;
    }

    status = __Rp1BusRequest(child, principal, request, buffer, length);
    DmConsumerRequestEnd(&child->Consumer, &child->Bus->Lock, &child->Bus->Idle);
    return status;
}

// The bus check of the cleanup after a driver (DmConsumerBusCheckFn). What
// the ended driver left is released in every state of the bus, so the
// cleanup is never refused.
static oserr_t
__Rp1CheckDriverLost(
    _In_ void* context)
{
    _CRT_UNUSED(context);
    return OS_EOK;
}

// DriverLost: the process of the child's driver has ended. Undoes what that
// driver set up, and leaves the child registered with its resources.
// Steps:
// 1. Mark the child busy, as a request does, so the cleanup can change it
//    without the bus lock while the removal of the runtime sees it as in use.
// 2. End its controller, so no more requests go to the ended driver.
// 3. Release its interrupt sources under the bus lock, as an interrupt
//    request does, because the runtime is shared by every child. The kernel
//    has already removed the interrupt groups of the ended process.
// 4. Release its supply choices, its dependencies and its use of the PHY
//    reset line (Rp1ChildPreparationEnd). The sources go first, because the
//    dependencies are kept while an interrupt still uses the child. The
//    device manager has released the DMA references of the driver already.
// 5. Mark the child idle again.
// Step 4 may send requests to the rp1 driver, so no lock is held for it. A
// step that fails is logged by the code that runs it, and the next step
// still runs.
static void
__Rp1BusDriverLost(
    _In_ void* context)
{
    struct Rp1Child* child = context;
    struct Rp1Bus*   bus = child->Bus;
    oserr_t          status;

    status = DmConsumerRequestBegin(&child->Consumer, &bus->Lock, &bus->Idle, __Rp1CheckDriverLost, child);
    if (status != OS_EOK) {
        ERROR("__Rp1BusDriverLost: device %u could not be marked busy, its driver's setup stays (%u)",
              child->DeviceId, status);
        return;
    }

    // No more requests go to the ended driver.
    DmDependencyLock();
    DmControllerEnd(&child->Consumer);
    DmDependencyUnlock();

    usched_mtx_lock(&bus->Lock);
    Rp1RuntimeReleaseChildSources(child);
    usched_mtx_unlock(&bus->Lock);

    Rp1ChildPreparationEnd(child);
    DmConsumerRequestEnd(&child->Consumer, &bus->Lock, &bus->Idle);
}

// RP1 child devices expose control requests and DMA queries, with no direct
// register access callback.
const DmDeviceBusOperations_t g_rp1ChildBusOperations = {
    .AddReference = __Rp1BusAddReference,
    .Release = __Rp1BusRelease,
    .DescribeDma = __Rp1BusDescribeDma,
    .PrepareDma = __Rp1BusPrepareDma,
    .ReleaseDma = __Rp1BusReleaseDma,
    .Control = __Rp1BusControl,
    .DriverLost = __Rp1BusDriverLost
};
