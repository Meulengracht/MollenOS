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
 * Devices that work as GPIO, clock, pin, reset, power domain or I2C controllers
 * for other devices, or as the way to the platform firmware. See
 * controller.c, gpio.h for the GPIO lines such a controller offers, and
 * firmware.h for the firmware requests.
 */

#ifndef __DEVICED_DEPENDENCY_CONTROLLER_CONTROLLER_H__
#define __DEVICED_DEPENDENCY_CONTROLLER_CONTROLLER_H__

#include <ddk/devices/controller.h>
#include <dependency/consumer/consumer.h>
#include <os/types/device.h>

// Every kind that a device of the firmware tree may name in a controller
// request. A bus may allow fewer of them (ControllerKinds in struct
// DmConsumerRequestRules): the platform bus allows all, the RP1 bus does not.
#define DM_CONTROLLER_TREE_KINDS (DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK | \
                                  DEVICE_CONTROLLER_FIRMWARE | DEVICE_CONTROLLER_I2C | \
                                  DEVICE_CONTROLLER_PINS | DEVICE_CONTROLLER_RESET | \
                                  DEVICE_CONTROLLER_POWER_DOMAIN)

// Every kind that a controller request may name, on any bus. The kinds of the
// ACPI device bus are among those of the firmware tree.
#define DM_CONTROLLER_KNOWN_KINDS DM_CONTROLLER_TREE_KINDS

/**
 * @brief Handle OSIOCTLREQUEST_CONTROLLER_ENABLE and OSIOCTLREQUEST_CONTROLLER_DISABLE.
 * DmConsumerRequest (consumer/requests.c) calls this for a device of any bus.
 * After a successful enable, it has the bus release the devices that waited
 * for the new owners. Needs the dependency lock. A disable of the pin kind
 * gives the lock back while it restores pin states that a failed rollback
 * left applied (controller/record.h), so the caller must hold no other lock
 * then: no bus lock and no operation lock.
 *
 * @param consumer Controller's device.
 * @param deviceId Registry ID of the controller's device. The contracts take
 *                 it as their first argument.
 * @param principal Verified process identity, already checked as the device's driver.
 * @param request One of the two controller requests.
 * @param buffer DeviceControllerRequest.
 * @param length Exact wire size.
 * @return See DeviceControllerEnable and DeviceControllerDisable in ddk/devices/controller.h.
 */
__EXTERN oserr_t
DmControllerControl(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       deviceId,
    _In_    uuid_t                       principal,
    _In_    enum OSIOCtlRequest          request,
    _In_    void*                        buffer,
    _In_    size_t                       length);

/**
 * @brief End a device's controller because the device is going away.
 * Later requests fail with OS_ENOTCONNECTED. The record is freed once no other
 * device uses it and no call to its driver is in flight. Needs the
 * dependency lock.
 *
 * @param consumer Device whose controller ends. Nothing happens without one.
 */
__EXTERN void
DmControllerEnd(
    _InOut_ struct DmDependencyConsumer* consumer);

/**
 * @brief Check whether any consumer still uses a clock, GPIO line, pin state,
 * reset line or power domain of this device's controller, or uses it as its
 * I2C controller. Expects the dependency lock to be held.
 *
 * @param consumer Device whose controller is checked.
 * @return Nonzero when the device has a controller with active users, 0 otherwise.
 */
__EXTERN int
DmControllerInUse(
    _In_ const struct DmDependencyConsumer* consumer);

/**
 * @brief Free ended controller records that no other device uses any more.
 * The records of every bus are checked.
 */
__EXTERN void
DmControllerCollect(void);

/**
 * @brief Check whether a driver serves a device that works as a controller
 * for other devices (GPIO, clock, pin, reset, power domain or I2C), or as the
 * way to the platform firmware. A system shutdown stops such a driver after the
 * drivers that do not, because the devices of those drivers may use its GPIO
 * lines, clocks, pin states, reset lines and power domains, also through the
 * supplies that deviced switches with them, may use it as their I2C
 * controller, and may ask the firmware for something. A controller that has ended does not count.
 *
 * @param driverHandle Endpoint of the driver, as the device registry keeps it.
 * @return Nonzero when a working controller's requests go to this driver.
 */
__EXTERN int
DmControllerServedBy(
    _In_ uuid_t driverHandle);

/**
 * @brief Handle OSIOCTLREQUEST_CONTROLLER_ENABLE and
 * OSIOCTLREQUEST_CONTROLLER_DISABLE for a device of the ACPI device bus
 * (stage N3 of docs/acpi-input-design.md), or for a PCI function that has an ACPI
 * node (bus/pci/acpi-node.c). The record is keyed by the device's namespace path,
 * which the connections of other devices name in their _CRS. Only
 * DEVICE_CONTROLLER_GPIO and DEVICE_CONTROLLER_I2C are accepted, and the PCI bus
 * refuses the first. After a successful enable, the bus releases the devices that
 * waited for this controller. Needs the dependency lock. Sends no request to
 * a driver.
 *
 * @param consumer The device's record. Only its Controller and Name are
 *                 used. Name is the path, for the shared log lines.
 * @param path     The device's path (\_SB_.GIO0). Must stay valid for the
 *                 lifetime of deviced.
 * @param deviceId Registry ID of the device.
 * @param principal Verified process identity, already checked as the
 *                 device's driver. The bus has checked that it prepared
 *                 the device.
 * @param request  One of the two controller requests.
 * @param buffer   DeviceControllerRequest.
 * @param length   Exact wire size.
 * @return OS_EOK, OS_EINVALPARAMS for a bad buffer or mask, OS_ENOTSUPPORTED
 *         for a kind the ACPI bus can't use, OS_EEXISTS for a kind already
 *         enabled, OS_EBUSY to disable GPIO while a pin is connected, or
 *         OS_ENOENT to disable a kind that is not enabled.
 */
__EXTERN oserr_t
DmControllerControlAcpi(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    const char*                  path,
    _In_    uuid_t                       deviceId,
    _In_    uuid_t                       principal,
    _In_    enum OSIOCtlRequest          request,
    _In_    void*                        buffer,
    _In_    size_t                       length);

/**
 * @brief Find the working controller of one kind for an ACPI path, and
 * tell where its requests go. The connections request of the ACPI bus
 * hands both IDs to the drivers of the devices wired to it.
 *
 * @param path         Namespace path with padded segments.
 * @param kind         DEVICE_CONTROLLER_GPIO or DEVICE_CONTROLLER_I2C.
 * @param deviceId     Receives the controller's device ID.
 * @param driverHandle Receives the endpoint of its driver.
 * @return OS_EOK, or OS_ENOENT when no working controller has the kind.
 */
__EXTERN oserr_t
DmControllerAcpiTarget(
    _In_  const char* path,
    _In_  uint32_t    kind,
    _Out_ uuid_t*     deviceId,
    _Out_ uuid_t*     driverHandle);

/**
 * @brief Find the working I2C controller of one firmware node, and tell where
 * its requests go. The connections request of a device tree device
 * (consumer/connections.c) hands both IDs to the driver of the device that
 * names the node. Needs the dependency lock.
 *
 * @param node         Firmware node of the controller's device.
 * @param deviceId     Receives the controller's device ID. Unchanged on failure.
 * @param driverHandle Receives the endpoint of its driver. Unchanged on failure.
 * @return OS_EOK, or OS_ENOENT when no working controller has the I2C kind for
 *         the node.
 */
__EXTERN oserr_t
DmControllerI2cTarget(
    _In_  uint32_t node,
    _Out_ uuid_t*  deviceId,
    _Out_ uuid_t*  driverHandle);

#endif //!__DEVICED_DEPENDENCY_CONTROLLER_CONTROLLER_H__
