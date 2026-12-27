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
 *
 * Device descriptions and the service code that handles their requests.
 */

#ifndef __DEVICED_DEVICE_BUS_H__
#define __DEVICED_DEVICE_BUS_H__

#include <ddk/devices/device.h>
#include <os/types/device.h>
#include <dma-types.h>

// The structure a registered description starts: Device_t, BusDevice_t,
// UsbDevice_t, PlatformDevice_t or AcpiDevice_t. The kind also picks the
// variant the description travels as to a driver.
typedef enum DmDeviceDescriptionKind {
    DmDeviceDescriptionGeneric,
    DmDeviceDescriptionBus,
    DmDeviceDescriptionUsb,
    DmDeviceDescriptionPlatform,
    DmDeviceDescriptionAcpi
} DmDeviceDescriptionKind_t;

typedef struct DmDeviceBusOperations {
    /**
     * @brief Increments the bus driver's reference count for this device so the
     * context pointer stays valid while the device is registered. If this fails,
     * the reference count must stay unchanged.
     *
     * @param context Bus-specific state passed when registering the device.
     * @return OS_EOK on success, or an error code from the bus code.
     */
    oserr_t (*AddReference)(
        _In_ void* context);

    /**
     * @brief Drops the device manager's reference once the device is removed and
     * all in-flight requests have finished.
     *
     * @param context Bus-specific state passed to AddReference.
     */
    void (*Release)(
        _In_ void* context);

    /**
     * @brief Handles a device control (ioctl) request from a driver or service.
     *
     * @param context Bus-specific state for the target device.
     * @param principal Calling process ID verified by the IPC server, or
     *                  UUID_INVALID when called internally by deviced.
     * @param request Control request code to run.
     * @param buffer Input and output buffer whose layout depends on request.
     * @param length Size of buffer in bytes.
     * @return OS_EOK on success, OS_ENOTSUPPORTED if the request is unknown,
     *         or a bus-specific error.
     */
    oserr_t (*Control)(
        _In_    void*               context,
        _In_    uuid_t              principal,
        _In_    enum OSIOCtlRequest request,
        _InOut_ void*               buffer,
        _In_    size_t              length);

    /**
     * @brief Stop all hardware under this host from reading or writing memory.
     * OS_EOK means no new memory access can start and none that already started
     * can finish. This includes devices without a driver and hardware shared
     * between devices. The stopped state is kept until the host is deliberately
     * set up again. After an error the stop may only be partly done.
     * This is separate from the normal DeviceStop. NULL means the bus cannot do it.
     * @param context Registered host state, kept alive by a request count.
     * @return OS_EOK only when everything has stopped, otherwise a stop error.
     */
    oserr_t (*StopDma)(
        _In_ void* context);

    /**
     * @brief Reads or writes a device configuration register.
     * The bus code is responsible for checking that the offset and access width
     * are valid for this device.
     *
     * @param context Bus-specific state for the target device.
     * @param direction Whether to read or write the register.
     * @param reg Register offset.
     * @param value Holds the value to write, or receives the value read.
     * @param width Access size in bytes.
     * @return OS_EOK on success, or a validation or hardware access error.
     */
    oserr_t (*AccessRegister)(
        _In_    void*        context,
        _In_    int          direction,
        _In_    unsigned int reg,
        _InOut_ size_t*      value,
        _In_    size_t       width);

    /**
     * @brief Reads a device's DMA settings without starting hardware or drivers.
     *
     * Used during device setup (such as publication) when deviced needs to know
     * which RAM ranges, parent host, address limit, and cache policy a device
     * uses before a driver loads. Do not power on hardware, prepare driver
     * resources, or keep a count of DMA users here. The device
     * manager keeps context valid for the length of this call and fills in
     * description->DeviceId after it returns. Callers that need the host routing
     * to stay fixed across multiple steps must guard against host changes on
     * their own.
     *
     * @param context Bus-specific state kept alive by the in-flight request.
     * @param description Filled in with the DMA ranges, host ID, address limit,
     *                    and cache policy when returning OS_EOK.
     * @return OS_EOK on success, OS_ENOTSUPPORTED if the device has no DMA route,
     *         or a bus error. On failure, hardware state and reference counts
     *         stay untouched.
     */
    oserr_t (*DescribeDma)(
        _In_  void*               context,
        _Out_ DmDmaDescription_t* description);

    /**
     * @brief Prepares a device for active DMA and returns its DMA settings.
     *
     * Drivers call into this path when they are ready to set up DMA buffers.
     * Unlike DescribeDma, this checks that the device may use DMA now: that the
     * bus takes new work, that the device is prepared, and by principal if the
     * bus restricts DMA to the driver that prepared it. Do not allocate hardware
     * resources, enable the device, or clear pending setup flags here.
     * Fill in the RAM ranges, a registered HostId, AddressLimit, and a known
     * CachePolicy (the device manager sets DeviceId).
     *
     * The bus counts nothing for a grant, and is not told when the DMA ends. The
     * device manager has counted a lease before this call, gives it back when
     * this fails, and otherwise keeps it until the driver's DMA has ended. While
     * DmDeviceDmaInUse (devices.h) tells that a lease is held, the bus must not
     * stop the device or release its clocks and supplies. To make that check
     * safe, a bus that switches these refuses this call with OS_EBUSY while a
     * request of the device runs.
     *
     * @param context Bus-specific state kept alive by the in-flight request.
     * @param principal Calling process ID verified by the IPC server, or
     *                  UUID_INVALID for a trusted internal call.
     * @param description Filled in with the DMA ranges, host ID, address limit,
     *                    and cache policy on success.
     * @return OS_EOK on success, or an error when the device may not use DMA.
     */
    oserr_t (*PrepareDma)(
        _In_  void*                    context,
        _In_  uuid_t                   principal,
        _Out_ struct DmDmaDescription* description);

    /**
     * @brief Undoes what the driver of a device left behind when its process
     * has ended (DmDeviceDriverLost in core/devices.c). The device stays
     * registered and keeps its resources and I/O handles. Only what the
     * driver set up is undone: the
     * preparation (clocks, supplies, resets, power domains, pin states), the
     * supply choices, the controller record, interrupt
     * leases and sources, bus mastering and the memory and I/O decoding of the
     * device, message interrupts and register windows, as far as the bus keeps
     * them. The kernel has already released the interrupt groups of the dead
     * process, so a release that answers that the interrupt is gone counts as
     * done.
     *
     * Called once per device, by the job that handles the driver's exit, after
     * every request of the driver has returned and its DMA lease is released.
     * No new request of the device is accepted meanwhile. No core lock, no bus
     * lock and no dependency lock is held by the caller, so the bus takes its
     * own locks and may wait for its device to be idle and call controller
     * drivers. The device manager keeps context alive for the call.
     *
     * It cannot fail the cleanup: it logs each thing it could not release and
     * goes on with the next one. NULL means the bus keeps nothing per driver.
     *
     * @param context Bus-specific state of the device.
     */
    void (*DriverLost)(
        _In_ void* context);
} DmDeviceBusOperations_t;

typedef struct DmDeviceBus {
    const DmDeviceBusOperations_t* Operations;
    void*                          Context;
} DmDeviceBus_t;

// The process that registers a device, see core/device-private.h.
struct DmDeviceRegistrant;

/**
 * @brief What the registry needs to add a device.
 * Registrant is the process that registers the device, and only that process may
 * remove it. It is NULL for a device that deviced publishes itself, which no
 * process can remove. The registry copies it.
 */
typedef struct DmDeviceRegistration {
    Device_t*                        Description;
    DmDeviceDescriptionKind_t        Kind;
    DmDeviceBus_t                    Bus;
    const struct DmDeviceRegistrant* Registrant;
} DmDeviceRegistration_t;

#endif //!__DEVICED_DEVICE_BUS_H__
