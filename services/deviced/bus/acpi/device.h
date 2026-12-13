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
 * The requests a driver sends to a device of the ACPI device bus (stage B2 of
 * docs/acpi-device-bus-design.md). bus.c registers each published device
 * with g_acpiDeviceOperations and one struct AcpiBusDevice as its context.
 * device.c answers the resources of the device, interrupts.c its interrupt
 * lines. Both read the resources that the walk kept from _CRS
 * (firmware/acpi/resources.h) and never call ACPICA.
 *
 * Only built in builds with ACPI support.
 */

#ifndef __DEVICED_BUS_ACPI_DEVICE_H__
#define __DEVICED_BUS_ACPI_DEVICE_H__

#include <bus/acpi/dma.h>
#include <core/interrupt-leases.h>
#include <ddk/devices/resources.h>
#include <device-bus.h>
#include <firmware/acpi/devices.h>
#include <os/usched/mutex.h>

/**
 * @brief One published device of the ACPI device bus, the context of its
 * bus operations. Node is the device in the list of the walk, which lives as
 * long as deviced. DeviceId points to its device ID, which publication
 * writes. Lock serializes the requests to the device. Io holds the I/O space
 * of each kept range, created on the first resources request, with Id
 * UUID_INVALID until then. Leases has one entry per interrupt line of the
 * device, NULL when it has none. The shared lease code
 * (core/interrupt-leases.h) keeps them. Dma is the device's DMA route and
 * HostId the device ID of the bus root, the DMA host of every device of the
 * bus. bus.c writes both once, after publication and before any driver is
 * bound or any DMA route is registered, and they never change afterwards.
 */
struct AcpiBusDevice {
    const struct AcpiNode*   Node;
    const uuid_t*            DeviceId;
    struct usched_mtx        Lock;
    DeviceIo_t               Io[ACPI_RESOURCES_MAX_RANGES];
    struct DmInterruptLease* Leases;
    struct AcpiBusDma        Dma;
    uuid_t                   HostId;
};

/**
 * The bus operations of every device of the ACPI device bus (device.c).
 */
extern const DmDeviceBusOperations_t g_acpiDeviceOperations;

/**
 * @brief Prepares the context of one device before it is published.
 *
 * @param device   The context to fill. Must be zero-initialized.
 * @param node     The device in the list of the walk.
 * @param deviceId Where publication writes the device ID.
 * @return OS_EOK, or OS_EOOM when the leases could not be allocated, which
 *         is logged.
 */
__EXTERN oserr_t
AcpiBusDeviceInitialize(
    _Out_ struct AcpiBusDevice*  device,
    _In_  const struct AcpiNode* node,
    _In_  const uuid_t*          deviceId);

/**
 * @brief OSIOCTLREQUEST_INTERRUPT_QUERY: describes one interrupt line of the
 * device as a fixed line of a kernel controller, without reserving it
 * (interrupts.c). Called with the device lock held.
 *
 * @param device The device.
 * @param buffer A struct DeviceInterruptSourceQuery with Index set and every
 *               other field zero. Receives the answer on success.
 * @param length The size of the buffer.
 * @return OS_EOK. OS_EINVALPARAMS for a bad buffer. OS_ENOTSUPPORTED when
 *         the index has no interrupt line. The error of the kernel when it
 *         refuses the line. Failures are logged and leave the buffer as it
 *         was.
 */
__EXTERN oserr_t
AcpiInterruptQuery(
    _In_    struct AcpiBusDevice* device,
    _InOut_ void*                 buffer,
    _In_    size_t                length);

/**
 * @brief OSIOCTLREQUEST_INTERRUPT_CONTROL: reserves, enables, disables or
 * releases the interrupt allocation of a driver on one interrupt line, with
 * the lease code that the platform bus uses too (core/interrupt-leases.h).
 * A reservation attaches the line to the allocation with
 * DeviceInterruptBusAttach and the flags of its descriptor (interrupts.c).
 * Called with the device lock held.
 *
 * @param device    The device.
 * @param principal The process of the driver, verified by the transport.
 * @param buffer    A struct DeviceInterruptSourceRequest.
 * @param length    The size of the buffer.
 * @return OS_EOK, or the error of the request, which is logged.
 */
__EXTERN oserr_t
AcpiInterruptControl(
    _InOut_ struct AcpiBusDevice* device,
    _In_    uuid_t                principal,
    _In_    void*                 buffer,
    _In_    size_t                length);

#endif //!__DEVICED_BUS_ACPI_DEVICE_H__
