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
 * answered here, the interrupt requests in interrupts.c. Everything is
 * answered from what the walk kept from _CRS. Other requests are not
 * supported. The DMA description is the route bus.c worked out (dma.c).
 *
 * The devices of the bus are never removed, as deviced does not handle
 * namespace changes yet (stage B5). So a reference needs no counting.
 */

#include <bus/acpi/device.h>
#include <core/io.h>
#include <ddk/utils.h>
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
    uint32_t count = node->Resources.InterruptCount;

    device->Node = node;
    device->DeviceId = deviceId;
    usched_mtx_init(&device->Lock, USCHED_MUTEX_PLAIN);
    for (uint32_t i = 0; i < ACPI_RESOURCES_MAX_RANGES; i++) {
        device->Io[i].Id = UUID_INVALID;
    }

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

// OSIOCTLREQUEST_DEVICE_RESOURCES. Creates the I/O space of each kept range
// and copies the list to buffer. Spaces made before a failure are kept, and
// a later request goes on from there, as on the platform bus. The ACPI bus
// has no PCI parent, so ParentPci stays zero.
static oserr_t
__AcpiResources(
    _InOut_ struct AcpiBusDevice* device,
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

    answer.Count = resources->RangeCount;
    memcpy(answer.Registers, device->Io, resources->RangeCount * sizeof(DeviceIo_t));
    *(struct DeviceResources*)buffer = answer;
    return OS_EOK;
}

// OSIOCTLREQUEST_DEVICE_SET_STAGE. The bus has nothing to switch: it runs no
// _PS0 or _PS3 (D22), and the registers of an ACPI device are reachable as
// firmware left them. So the stage is only checked. The device manager
// already refuses DeviceStart, which lets a device do DMA, to a driver
// without a DMA binding (DmHandleIoctl). Drivers call DeviceSetStage on
// every bus, so answering it here keeps them free of ACPI cases.
static oserr_t
__AcpiSetStage(
    _In_ const struct AcpiBusDevice* device,
    _In_ const void*                 buffer,
    _In_ size_t                      length)
{
    enum DeviceStage stage;

    if (buffer == NULL || length != sizeof(enum DeviceStage)) {
        ERROR("acpi: %s got a stage buffer %p of length %zu", device->Node->Description.Path, buffer, length);
        return OS_EINVALPARAMS;
    }

    stage = *(const enum DeviceStage*)buffer;
    if (stage != DevicePrepare && stage != DeviceStart && stage != DeviceStop) {
        ERROR("acpi: %s got the unknown stage %u", device->Node->Description.Path, stage);
        return OS_EINVALPARAMS;
    }

    TRACE("acpi: %s moves to stage %u", device->Node->Description.Path, stage);
    return OS_EOK;
}

// Runs a device request under the device lock.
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

    usched_mtx_lock(&device->Lock);
    switch (request) {
        case OSIOCTLREQUEST_DEVICE_RESOURCES:
            status = __AcpiResources(device, buffer, length);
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
        default:
            TRACE("acpi: %s does not support request %u", device->Node->Description.Path, request);
            status = OS_ENOTSUPPORTED;
            break;
    }
    usched_mtx_unlock(&device->Lock);
    return status;
}

// DescribeDma: the route bus.c worked out. Nothing in the device changes.
static oserr_t
__AcpiDescribeDma(
    _In_  void*               context,
    _Out_ DmDmaDescription_t* description)
{
    const struct AcpiBusDevice* device = context;

    return AcpiBusDmaDescribe(&device->Dma, device->HostId, description);
}

// PrepareDma: the same description. The device manager has already checked
// that principal is the driver bound to the device. An ACPI device has no
// clocks or power that DMA would keep on (D22), so no reference is taken and
// there is no ReleaseDma.
static oserr_t
__AcpiPrepareDma(
    _In_  void*                    context,
    _In_  uuid_t                   principal,
    _Out_ struct DmDmaDescription* description)
{
    const struct AcpiBusDevice* device = context;
    oserr_t                     status;

    status = AcpiBusDmaDescribe(&device->Dma, device->HostId, description);
    if (status != OS_EOK) {
        WARNING("acpi: %s has no DMA (%s), DMA for process %u is refused", device->Node->Description.Path,
                AcpiBusDmaRouteName(device->Dma.Route), principal);
    }
    return status;
}

const DmDeviceBusOperations_t g_acpiDeviceOperations = {
    .AddReference = __AcpiAddReference,
    .Release = __AcpiRelease,
    .Control = __AcpiControl,
    .DescribeDma = __AcpiDescribeDma,
    .PrepareDma = __AcpiPrepareDma
};
