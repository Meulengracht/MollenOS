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
 *
 * Device-level DMA description queries and DMA lease management.
 */

#include <ddk/utils.h>
#include <limits.h>
#include <stdlib.h>

#include "device-private.h"
#include "dma-private.h"

oserr_t
DmDeviceDescribeDma(
    _In_  uuid_t              deviceId,
    _Out_ DmDmaDescription_t* descriptionOut)
{
    DmDevice_t*                    device;
    const DmDeviceBusOperations_t* operations;
    DmDmaDescription_t             description = { 0 };
    oserr_t                        status;

    if (descriptionOut == NULL) {
        ERROR("DmDeviceDescribeDma: missing output for device %u", deviceId);
        return OS_EINVALPARAMS;
    }

    status = DmDeviceRequestAcquire(deviceId, &device);
    if (status != OS_EOK) {
        WARNING("DmDeviceDescribeDma: request for device %u failed: %u", deviceId, status);
        return status;
    }

    operations = device->Bus.Operations;
    if (operations == NULL || operations->DescribeDma == NULL) {
        DmDeviceRequestRelease(device);
        return OS_ENOTSUPPORTED;
    }

    // The active request keeps the device and its bus state alive while
    // DescribeDma runs. This does not prepare hardware or take a DMA lease.
    // descriptionOut is only written if the callback succeeds.
    // OS_ENOTSUPPORTED means the device has no DMA route, the same answer as
    // a bus without the callback. Each bus logs why when it decides that (the
    // ACPI bus once per device, at trace level, with a summary line), so it
    // is no failure here. Every other status is.
    status = operations->DescribeDma(device->Bus.Context, &description);
    if (status == OS_ENOTSUPPORTED) {
        TRACE("DmDeviceDescribeDma: device %u has no DMA route", deviceId);
        DmDeviceRequestRelease(device);
        return status;
    }
    if (status != OS_EOK) {
        WARNING("DmDeviceDescribeDma: DescribeDma device %u failed: %u", deviceId, status);
        DmDeviceRequestRelease(device);
        return status;
    }

    // Device removal may have started while DescribeDma ran without the lock,
    // or the process of the device's driver may have ended. Only copy the
    // result out if the device is still active, as __DevicePrepareDma does.
    usched_mtx_lock(&g_dmDevicesLock);
    if (device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded) {
        status = OS_EBUSY;
    } else {
        description.DeviceId = deviceId;
        *descriptionOut = description;
    }
    usched_mtx_unlock(&g_dmDevicesLock);
    DmDeviceRequestRelease(device);
    return status;
}

static oserr_t
__DevicePrepareDma(
    _In_    uuid_t              deviceId,
    _In_    uint64_t            principal,
    _InOut_ struct DmDmaLease** leaseOut)
{
    DmDevice_t*                    device;
    const DmDeviceBusOperations_t* operations;
    struct DmDmaLease*             lease;
    oserr_t                        status;
    TRACE("__DevicePrepareDma(device=%u)", deviceId);

    // Require an empty (NULL) lease slot. Overwriting an existing pointer
    // would leak that lease and permanently block device removal.
    if (leaseOut == NULL) {
        WARNING("__DevicePrepareDma: missing lease output for device %u", deviceId);
        return OS_EINVALPARAMS;
    }
    if (*leaseOut != NULL) {
        WARNING("__DevicePrepareDma: lease output for device %u is occupied", deviceId);
        return OS_EBUSY;
    }

    status = DmDeviceRequestAcquire(deviceId, &device);
    if (status != OS_EOK) {
        WARNING("__DevicePrepareDma: could not acquire device %u: %u", deviceId, status);
        return status;
    }

    // Check the full 64-bit principal first. It is only narrowed to 32 bits
    // later, because the existing bus interface takes a smaller ID. The caller
    // already holds g_dmDmaLock, and the assignment is only cleared by
    // DmDeviceDriverLost under that lock once every request has returned, so
    // it cannot change under us. Our request keeps the device entry alive
    // until the bus has answered.
    usched_mtx_lock(&g_dmDevicesLock);
    if (device->DriverId == UUID_INVALID || device->DriverPrincipal != principal) {
        usched_mtx_unlock(&g_dmDevicesLock);
        WARNING("__DevicePrepareDma: device %u principal %llu is not assigned",
                deviceId, (unsigned long long)principal);
        DmDeviceRequestRelease(device);
        return OS_EPERMISSIONS;
    }
    usched_mtx_unlock(&g_dmDevicesLock);

    if (principal > UINT32_MAX) {
        WARNING("__DevicePrepareDma: device %u principal %llu exceeds the bus interface",
                deviceId, (unsigned long long)principal);
        DmDeviceRequestRelease(device);
        return OS_EOVERFLOW;
    }

    operations = device->Bus.Operations;
    if (operations == NULL || operations->PrepareDma == NULL) {
        TRACE("__DevicePrepareDma: device %u has no DMA preparation callback", deviceId);
        DmDeviceRequestRelease(device);
        return OS_ENOTSUPPORTED;
    }

    lease = calloc(1, sizeof(struct DmDmaLease));
    if (lease == NULL) {
        ERROR("__DevicePrepareDma: failed to allocate lease for device %u", deviceId);
        DmDeviceRequestRelease(device);
        return OS_EOOM;
    }

    // Count the lease before the bus is asked. The bus grants DMA only while no
    // request of the device runs, and a DeviceStop looks at the count only
    // after it has marked the device busy (DmDeviceDmaInUse). So a stop that
    // comes after the grant always sees the lease, and never releases the
    // clocks of a device whose driver was just allowed to use DMA.
    usched_mtx_lock(&g_dmDevicesLock);
    if (device->DmaLeases == UINT_MAX) {
        usched_mtx_unlock(&g_dmDevicesLock);
        WARNING("__DevicePrepareDma: lease count overflow for device %u", deviceId);
        DmDeviceRequestRelease(device);
        free(lease);
        return OS_EOVERFLOW;
    }
    device->DmaLeases++;
    usched_mtx_unlock(&g_dmDevicesLock);

    // The bus callback may take its own locks, so it runs without
    // g_dmDevicesLock. ActiveRequests keeps the device alive meanwhile.
    status = operations->PrepareDma(
        device->Bus.Context,
        (uuid_t)principal,
        &lease->Description
    );
    if (status != OS_EOK) {
        WARNING("__DevicePrepareDma: dma for device %u failed: %u", deviceId, status);
    }

    // Drop the temporary request. The lease stays only when the bus granted
    // DMA and neither removal nor the driver cleanup started meanwhile. The
    // bus keeps nothing for a grant, so there is nothing to undo there.
    usched_mtx_lock(&g_dmDevicesLock);
    if (status == OS_EOK && (device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded)) {
        WARNING("__DevicePrepareDma: device %u removal or driver cleanup started during preparation", deviceId);
        status = OS_EBUSY;
    }
    if (status == OS_EOK) {
        lease->Device = device;
        lease->Description.DeviceId = deviceId;
    } else {
        device->DmaLeases--;
    }
    device->ActiveRequests--;
    usched_mtx_unlock(&g_dmDevicesLock);

    // Without a lease, another thread may destroy device from here on.
    if (status != OS_EOK) {
        free(lease);
        return status;
    }

    *leaseOut = lease;
    TRACE("__DevicePrepareDma: committed lease for device %u", deviceId);
    return OS_EOK;
}

oserr_t
DmDevicePrepareDmaForPrincipal(
    _In_    uuid_t              deviceId,
    _In_    uint64_t            principal,
    _InOut_ struct DmDmaLease** leaseOut)
{
    if (principal == UUID_INVALID) {
        WARNING("DmDevicePrepareDmaForPrincipal: invalid principal %llu for device %u",
                (unsigned long long)principal, deviceId);
        return OS_EPERMISSIONS;
    }
    return __DevicePrepareDma(deviceId, principal, leaseOut);
}

const struct DmDmaDescription*
DmDmaLeaseGetDescription(
    _In_ const struct DmDmaLease* lease)
{
    // The stored description stays valid until DmDmaLeaseRelease frees it.
    return lease == NULL ? NULL : &lease->Description;
}

void
DmDmaLeaseRelease(
    _InOut_ struct DmDmaLease** lease)
{
    struct DmDmaLease* current;

    // Clear the caller's pointer right away so calling release twice on the
    // same slot is safe. We skip looking up the device by ID because release
    // still has to work after removal has started.
    if (lease == NULL || *lease == NULL) {
        return;
    }

    current = *lease;
    *lease = NULL;

    // This lease is still counted in DmaLeases, so the device entry is alive.
    usched_mtx_lock(&g_dmDevicesLock);
    TRACE("DmDmaLeaseRelease: releasing lease for device %u", current->Device->Device->Id);
    current->Device->DmaLeases--;
    usched_mtx_unlock(&g_dmDevicesLock);

    // Once DmaLeases drops, another thread may destroy current->Device. Only
    // touch current from here on.
    free(current);
}

int
DmDeviceDmaInUse(
    _In_ uuid_t deviceId)
{
    DmDevice_t* device;
    int         inUse;

    usched_mtx_lock(&g_dmDevicesLock);
    device = DmDeviceFindLocked(deviceId);
    inUse = device != NULL && device->DmaLeases != 0;
    usched_mtx_unlock(&g_dmDevicesLock);
    return inUse;
}

oserr_t
DmDeviceStopDma(
    _In_ uuid_t host)
{
    DmDevice_t* device;
    oserr_t     status;

    // A DMA stop must still work once removal has started. Count this request
    // by hand, because the normal way of taking one refuses devices that are
    // being removed.
    usched_mtx_lock(&g_dmDevicesLock);

    device = DmDeviceFindLocked(host);
    if (device == NULL) {
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_ENOENT;
    }

    if (device->ActiveRequests == UINT_MAX) {
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_EOVERFLOW;
    }
    device->ActiveRequests++;

    usched_mtx_unlock(&g_dmDevicesLock);

    if (device->Bus.Operations == NULL || device->Bus.Operations->StopDma == NULL) {
        status = OS_ENOTSUPPORTED;
    } else {
        status = device->Bus.Operations->StopDma(device->Bus.Context);
        if (status != OS_EOK) {
            WARNING("DmDeviceStopDma: host %u physical stop failed: %u", host, status);
        }
    }

    DmDeviceRequestRelease(device);
    return status;
}
