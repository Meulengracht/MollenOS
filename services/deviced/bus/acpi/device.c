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
 * The bus operations of a device of the ACPI device bus (stages B2 and B3 of
 * docs/acpi-device-bus-design.md). The device manager only passes requests
 * from the driver bound to the device. __AcpiControl takes the device lock
 * and sorts a request to its handler: the resources and the stage are
 * answered here, the interrupt requests in interrupts.c, the connections and
 * the controller requests in connections.c. Everything is answered from what
 * the walk kept from _CRS. The one exception is an evaluation of an object
 * of the device (__AcpiEvaluate), which waits for the AML thread without
 * the device lock. Other requests are not supported. The DMA
 * description is the route bus.c worked out (dma.c). __AcpiDriverLost undoes
 * what a driver left behind when its process ended.
 *
 * The devices of the bus are never removed, as deviced does not handle
 * namespace changes yet (stage B5). So a reference needs no counting.
 */

#include <bus/acpi/device.h>
#include <core/io.h>
#include <firmware/acpi/evaluate.h>
#include <os/syslog.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>
#include <devices.h>
#include <stdlib.h>
#include <string.h>

// The highest x86 I/O port.
#define __PORT_LIMIT 0xFFFFU

oserr_t
AcpiBusDeviceInitialize(
    _Out_ struct AcpiBusDevice*  device,
    _In_  const struct AcpiNode* node,
    _In_  const uuid_t*          deviceId)
{
    uint32_t count;
    oserr_t  status;

    device->Node = node;
    device->DeviceId = deviceId;
    device->Stage = AcpiBusStageStopped;
    device->Consumer.Name = node->Description.Path;
    device->Consumer.Binding = DmConsumerBindingAllowed;
    usched_mtx_init(&device->Lock, USCHED_MUTEX_PLAIN);
    for (uint32_t i = 0; i < ACPI_RESOURCES_MAX_RANGES; i++) {
        device->Io[i].Id = UUID_INVALID;
    }

    // A GpioInt connection is one more interrupt line, so the routes are
    // counted before the leases.
    status = AcpiConnectionsInitialize(device);
    if (status != OS_EOK) {
        return status;
    }
    count = AcpiBusDeviceLineCount(device);

    if (count == 0) {
        device->Leases = NULL;
        return OS_EOK;
    }

    device->Leases = calloc(count, sizeof(struct DmInterruptLease));
    if (device->Leases == NULL) {
        ERROR("acpi: no memory for the %u interrupt leases of %s", count, node->Description.Path);
        return OS_EOOM;
    }
    for (uint32_t i = 0; i < count; i++) {
        device->Leases[i].Principal = UUID_INVALID;
        device->Leases[i].Allocation = UUID_INVALID;
        device->Leases[i].State = DmInterruptLeaseFree;
    }
    return OS_EOK;
}

// The devices are never removed, so there is nothing to count.
static oserr_t
__AcpiAddReference(
    _In_ void* context)
{
    _CRT_UNUSED(context);
    return OS_EOK;
}

static void
__AcpiRelease(
    _In_ void* context)
{
    _CRT_UNUSED(context);
}

// Creates the I/O space of one kept range: memory through the device
// manager's registration, ports on x86 only.
static oserr_t
__CreateIo(
    _In_  const struct AcpiBusDevice* device,
    _In_  const struct AcpiRange*     range,
    _Out_ DeviceIo_t*                 io)
{
    oserr_t status;

    if (range->Kind == AcpiRangeMemory) {
        // DmIoCreateMemory logs its own failure.
        return DmIoCreateMemory(io, range->Base, range->Length);
    }

    if (range->Base > __PORT_LIMIT || range->Length - 1 > __PORT_LIMIT - range->Base) {
        ERROR("acpi: %s has ports 0x%llx to 0x%llx, past the last port",
              device->Node->Description.Path, (unsigned long long)range->Base,
              (unsigned long long)(range->Base + range->Length - 1));
        return OS_ENOTSUPPORTED;
    }

    status = DeviceIoCreatePort(io, (uint16_t)range->Base, (size_t)range->Length);
    if (status != OS_EOK) {
        ERROR("acpi: the ports 0x%llx of %s could not be registered (%u)",
              (unsigned long long)range->Base, device->Node->Description.Path, status);
    }
    return status;
}

// Removes the register windows of the manifest that were registered for the
// device. The driver has released its mappings before it stops the device.
// A failure is logged, and the windows stay for the next attempt.
static oserr_t
__RemoveWindows(
    _InOut_ struct AcpiBusDevice* device)
{
    oserr_t status;

    if (device->WindowCount == 0) {
        return OS_EOK;
    }
    status = DmIoDestroy(device->Windows, device->WindowCount);
    if (status != OS_EOK) {
        ERROR("acpi: the register windows of %s could not be removed (%u)", device->Node->Description.Path, status);
        return status;
    }
    device->WindowCount = 0;
    return OS_EOK;
}

// Tells whether the windows registered for the device are those of a
// manifest, in the same order.
static int
__WindowsMatch(
    _In_ const struct AcpiBusDevice*         device,
    _In_ const struct DriverRegisterWindows* windows)
{
    if (device->WindowCount != windows->Count) {
        return 0;
    }
    for (uint32_t i = 0; i < windows->Count; i++) {
        if (device->Windows[i].Access.Memory.PhysicalBase != windows->Windows[i].Address ||
            device->Windows[i].Access.Memory.Length != windows->Windows[i].Length) {
            return 0;
        }
    }
    return 1;
}

// Registers the register windows that the manifest of the device's driver
// declares (stage N4 of docs/acpi-input-design.md, decision 2). They are
// registered once and kept while the driver keeps the device. The kernel
// refuses a window over RAM or over a range another registration has, and
// that error is passed on with one line. Windows of an earlier driver with
// another manifest are removed first.
static oserr_t
__RegisterWindows(
    _InOut_ struct AcpiBusDevice* device,
    _In_    uuid_t                principal,
    _In_    uint32_t              rangeCount)
{
    struct DriverRegisterWindows windows;
    uuid_t                       driverHandle;
    oserr_t                      status;

    status = DmDeviceGetDriver(*device->DeviceId, principal, &driverHandle);
    if (status != OS_EOK) {
        ERROR("acpi: the driver of %s could not be found for its resources (%u)", device->Node->Description.Path,
              status);
        return status;
    }

    status = DmDriverRegisterWindows(driverHandle, &windows);
    if (status != OS_EOK) {
        ERROR("acpi: the manifest of the driver of %s could not be read (%u)", device->Node->Description.Path,
              status);
        return status;
    }

    if (windows.Count > ACPI_RESOURCES_MAX_RANGES - rangeCount) {
        ERROR("acpi: %s has %u ranges, the %u register windows of its driver do not fit", device->Node->Description.Path,
              rangeCount, windows.Count);
        return OS_ENOTSUPPORTED;
    }

    if (__WindowsMatch(device, &windows)) {
        return OS_EOK;
    }

    status = __RemoveWindows(device);
    if (status != OS_EOK) {
        return status;
    }

    for (uint32_t i = 0; i < windows.Count; i++) {
        status = DmIoCreateMemory(&device->Windows[i], windows.Windows[i].Address, windows.Windows[i].Length);
        if (status != OS_EOK) {
            if (device->WindowLog == AcpiBusWindowLogQuiet) {
                ERROR("acpi: the register window 0x%llx+0x%llx of the driver of %s was refused (%u), "
                      "later refusals are not logged", (unsigned long long)windows.Windows[i].Address,
                      (unsigned long long)windows.Windows[i].Length, device->Node->Description.Path, status);
                device->WindowLog = AcpiBusWindowLogRefusalShown;
            }
            // The windows before it go again, so a retry starts clean.
            device->WindowCount = i;
            (void)__RemoveWindows(device);
            return status;
        }
    }
    device->WindowCount = windows.Count;
    return OS_EOK;
}

// OSIOCTLREQUEST_DEVICE_RESOURCES. Creates the I/O space of each kept range,
// then registers the register windows of the driver's manifest, and copies
// the list to buffer: the ranges of _CRS first, then the windows in manifest
// order. Spaces made before a failure are kept, and a later request goes on
// from there, as on the platform bus. The ACPI bus has no PCI parent, so
// ParentPci stays zero.
static oserr_t
__AcpiResources(
    _InOut_ struct AcpiBusDevice* device,
    _In_    uuid_t                principal,
    _Out_   void*                 buffer,
    _In_    size_t                length)
{
    const struct AcpiResources* resources = &device->Node->Resources;
    struct DeviceResources      answer = { 0 };
    oserr_t                     status;

    if (buffer == NULL || length != sizeof(struct DeviceResources)) {
        ERROR("acpi: %s got a resources buffer %p of length %zu", device->Node->Description.Path, buffer, length);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < resources->RangeCount; i++) {
        if (device->Io[i].Id != UUID_INVALID) {
            continue;
        }

        status = __CreateIo(device, &resources->Ranges[i], &device->Io[i]);
        if (status != OS_EOK) {
            ERROR("acpi: range %u of %s at 0x%llx could not be registered (%u)", i,
                  device->Node->Description.Path, (unsigned long long)resources->Ranges[i].Base, status);
            return status;
        }
    }

    status = __RegisterWindows(device, principal, resources->RangeCount);
    if (status != OS_EOK) {
        return status;
    }

    answer.Count = resources->RangeCount + device->WindowCount;
    memcpy(answer.Registers, device->Io, resources->RangeCount * sizeof(DeviceIo_t));
    memcpy(&answer.Registers[resources->RangeCount], device->Windows, device->WindowCount * sizeof(DeviceIo_t));
    *(struct DeviceResources*)buffer = answer;
    return OS_EOK;
}

// OSIOCTLREQUEST_DEVICE_SET_STAGE. The bus has nothing to switch: it runs no
// _PS0 or _PS3 (D22), and the registers of an ACPI device are reachable as
// firmware left them. So the stage is only checked and recorded, and a
// device that works as a controller for others can't be stopped. The device
// manager already refuses DeviceStart, which lets a device do DMA, to a
// driver without a DMA binding (DmHandleIoctl). Drivers call DeviceSetStage
// on every bus, so answering it here keeps them free of ACPI cases.
static oserr_t
__AcpiSetStage(
    _InOut_ struct AcpiBusDevice* device,
    _In_    const void*           buffer,
    _In_    size_t                length)
{
    enum DeviceStage stage;
    int              worksAsController;
    oserr_t          status;

    if (buffer == NULL || length != sizeof(enum DeviceStage)) {
        ERROR("acpi: %s got a stage buffer %p of length %zu", device->Node->Description.Path, buffer, length);
        return OS_EINVALPARAMS;
    }

    stage = *(const enum DeviceStage*)buffer;
    if (stage != DevicePrepare && stage != DeviceStart && stage != DeviceStop) {
        ERROR("acpi: %s got the unknown stage %u", device->Node->Description.Path, stage);
        return OS_EINVALPARAMS;
    }

    // A device that works as a controller is not stopped while other devices
    // may send it requests. The dependency lock protects the field: a request
    // of another device may free an ended controller record at any time.
    if (stage == DeviceStop) {
        DmDependencyLock();
        worksAsController = device->Consumer.Controller != NULL;
        DmDependencyUnlock();
        if (worksAsController) {
            WARNING("acpi: %s still works as a controller, it can't be stopped (%u)",
                    device->Node->Description.Path, OS_EBUSY);
            return OS_EBUSY;
        }
    }

    // A stopped driver gives its register windows back. When the process of
    // the driver ends, __AcpiDriverLost removes them.
    if (stage == DeviceStop) {
        status = __RemoveWindows(device);
        if (status != OS_EOK) {
            return status;
        }
    }

    TRACE("acpi: %s moves to stage %u", device->Node->Description.Path, stage);
    switch (stage) {
        case DevicePrepare: device->Stage = AcpiBusStagePrepared; break;
        case DeviceStart:   device->Stage = AcpiBusStageStarted; break;
        default:            device->Stage = AcpiBusStageStopped; break;
    }
    return OS_EOK;
}

/**
 * @brief OSIOCTLREQUEST_ACPI_EVALUATE: evaluates one object of the device
 * for its driver (ddk/devices/acpi_evaluate.h).
 *
 * The wait for the AML thread can last up to its deadline, and an address
 * space handler that a later stage adds (GPIO, for example) may send a
 * request to the bus from inside the method. So the device lock is only
 * held to mark the evaluation as running and to clear the mark, never
 * during the wait. What the evaluation reads of the device, the handle and
 * the path of its node, does not change after the walk. The mark lets one
 * evaluation per device run at a time. It is cleared when the wait ends,
 * also when the deadline passed, so a later request queues behind the one
 * the AML thread still runs.
 *
 * @param device The device. The device manager only passes requests of the
 *               driver bound to it.
 * @param buffer A struct DeviceAcpiEvaluateRequest, answered in place.
 * @param length The size of the buffer.
 * @return OS_EOK, OS_EINVALPARAMS for a bad buffer, OS_EBUSY while another
 *         evaluation of the device runs, or the error of the check or of
 *         the evaluation (firmware/acpi/evaluate.h).
 */
static oserr_t
__AcpiEvaluate(
    _InOut_ struct AcpiBusDevice* device,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    const char* path = device->Node->Description.Path;
    oserr_t     status;

    if (buffer == NULL || length != sizeof(struct DeviceAcpiEvaluateRequest)) {
        ERROR("acpi: %s got an evaluation buffer %p of length %zu", path, buffer, length);
        return OS_EINVALPARAMS;
    }

    // Logs its own refusal.
    status = AcpiEvaluateCheckRequest(path, buffer);
    if (status != OS_EOK) {
        return status;
    }

    usched_mtx_lock(&device->Lock);
    if (device->Evaluation == AcpiBusEvaluationRunning) {
        usched_mtx_unlock(&device->Lock);
        WARNING("acpi: %s already runs an evaluation for its driver (%u)", path, OS_EBUSY);
        return OS_EBUSY;
    }
    device->Evaluation = AcpiBusEvaluationRunning;
    usched_mtx_unlock(&device->Lock);

    // The AML thread logs a failure with its reason.
    status = AcpiNamespaceEvaluate(device->Node->Handle, path, buffer);

    usched_mtx_lock(&device->Lock);
    device->Evaluation = AcpiBusEvaluationIdle;
    usched_mtx_unlock(&device->Lock);
    return status;
}

// Runs a device request under the device lock. An evaluation runs without
// it (__AcpiEvaluate).
static oserr_t
__AcpiControl(
    _In_    void*               context,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    struct AcpiBusDevice* device = context;
    oserr_t               status;

    if (request == OSIOCTLREQUEST_ACPI_EVALUATE) {
        return __AcpiEvaluate(device, buffer, length);
    }

    usched_mtx_lock(&device->Lock);
    switch (request) {
        case OSIOCTLREQUEST_DEVICE_RESOURCES:
            status = __AcpiResources(device, principal, buffer, length);
            break;
        case OSIOCTLREQUEST_INTERRUPT_QUERY:
            status = AcpiInterruptQuery(device, buffer, length);
            break;
        case OSIOCTLREQUEST_INTERRUPT_CONTROL:
            status = AcpiInterruptControl(device, principal, buffer, length);
            break;
        case OSIOCTLREQUEST_DEVICE_SET_STAGE:
            status = __AcpiSetStage(device, buffer, length);
            break;
        case OSIOCTLREQUEST_DEVICE_CONNECTIONS:
            status = AcpiConnectionsQuery(device, buffer, length);
            break;
        case OSIOCTLREQUEST_CONTROLLER_ENABLE:
        case OSIOCTLREQUEST_CONTROLLER_DISABLE:
            status = AcpiConnectionsController(device, principal, request, buffer, length);
            break;
        default:
            TRACE("acpi: %s does not support request %u", device->Node->Description.Path, request);
            status = OS_ENOTSUPPORTED;
            break;
    }
    usched_mtx_unlock(&device->Lock);
    return status;
}

// DescribeDma: the route bus.c worked out. Nothing in the device changes.
// The device is its own DMA host, so it is a recovery group of its own. When its
// driver ends with DMA open, no other device of the bus loses its DMA. Devices
// may share a reset line or a DMA engine without the namespace saying so. That
// is safe here. The bus cannot stop DMA, so the kernel never frees the memory of
// a group that had to stop. If the bus gets a StopDma, the devices that share
// such hardware need one common host here.
static oserr_t
__AcpiDescribeDma(
    _In_  void*               context,
    _Out_ DmDmaDescription_t* description)
{
    const struct AcpiBusDevice* device = context;

    return AcpiBusDmaDescribe(&device->Dma, *device->DeviceId, device->Node->Description.Path, description);
}

// PrepareDma: the same description. The device manager has already checked
// that principal is the driver bound to the device. An ACPI device has no
// clocks or power that DMA would keep on (D22), so a stop does not ask whether
// DMA is in use.
static oserr_t
__AcpiPrepareDma(
    _In_  void*                    context,
    _In_  uuid_t                   principal,
    _Out_ struct DmDmaDescription* description)
{
    const struct AcpiBusDevice* device = context;
    oserr_t                     status;

    status = AcpiBusDmaDescribe(&device->Dma, *device->DeviceId, device->Node->Description.Path, description);
    if (status != OS_EOK) {
        WARNING("acpi: %s has no DMA (%s), DMA for process %u is refused", device->Node->Description.Path,
                AcpiBusDmaRouteName(device->Dma.Route), principal);
    }
    return status;
}

// DriverLost: the process of the device's driver has ended. Undoes what that
// driver set up, and leaves the device published with the I/O space of its
// _CRS ranges for its next driver.
// Steps:
// 1. End its controller record, so no more requests go to the ended driver.
// 2. Release its interrupt lines and disconnect the GpioInt pins they used
//    (AcpiInterruptsRelease). The kernel has already removed the interrupt
//    groups of the ended process.
// 3. Remove the register windows of the driver's manifest.
// 4. Move the device back to the stopped stage. The bus switches nothing
//    for a stage, so this only records that no driver prepared it.
// Everything runs under the device lock, as a request does. A step that
// fails is logged, and the next step still runs.
static void
__AcpiDriverLost(
    _In_ void* context)
{
    struct AcpiBusDevice* device = context;
    oserr_t               status;

    usched_mtx_lock(&device->Lock);
    DmDependencyLock();
    DmControllerEnd(&device->Consumer);
    DmDependencyUnlock();

    AcpiInterruptsRelease(device);

    // The driver can no longer use its mappings of the windows.
    // __RemoveWindows logs its own failure, and the windows then stay
    // recorded. A next driver with the same manifest uses them again, and
    // one with another manifest removes them first.
    status = __RemoveWindows(device);
    if (status != OS_EOK) {
        ERROR("acpi: %s keeps the register windows of its ended driver (%u)", device->Node->Description.Path,
              status);
    }

    device->Stage = AcpiBusStageStopped;
    usched_mtx_unlock(&device->Lock);
}

const DmDeviceBusOperations_t g_acpiDeviceOperations = {
    .AddReference = __AcpiAddReference,
    .Release = __AcpiRelease,
    .Control = __AcpiControl,
    .DescribeDma = __AcpiDescribeDma,
    .PrepareDma = __AcpiPrepareDma,
    .DriverLost = __AcpiDriverLost
};
