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
 * The ACPI node of a PCI function: the device in the ACPI tables whose _ADR names
 * the function. Firmware puts methods and child devices of the function there.
 * The PCI bus finds the node when it publishes the function, and the driver of the
 * function can use it in two ways:
 *   Controller  DeviceControllerEnable (ddk/devices/controller.h) makes the
 *               function the I2C controller of the node's path. The devices of the
 *               ACPI device bus that wait for that path then get their drivers.
 *   Evaluate    DeviceAcpiEvaluate (ddk/devices/acpi_evaluate.h) runs one object
 *               directly below the node.
 * The driver never names a path. It gets the node of its own function or none.
 *
 * The walk of the ACPI device bus calls such a device a companion of its parent's
 * bus (AcpiNodeCompanion in firmware/acpi/devices.h) and does not publish it.
 *
 * Locks: the dependency lock protects the stage and the controller, and the PCI
 * critical section protects the evaluation state. Neither is held while deviced
 * waits for the AML thread, so no function here may be called with the PCI critical
 * section held.
 */

#ifndef __DEVICED_BUS_PCI_ACPI_NODE_H__
#define __DEVICED_BUS_PCI_ACPI_NODE_H__

#include <os/osdefs.h>
#include <os/types/device.h>

struct PciDevice;

/**
 * @brief Finds the ACPI node of a function and keeps it in the function
 * (PciDevice_t.AcpiNode). Called when the function is published, before it can get
 * a driver. Waits for the AML thread.
 *
 * Only a function that may get a driver, on a host with an ACPI root, is looked up.
 * A function without a node logs nothing. When the lookup fails, or firmware lists
 * two usable devices for the function, one warning is logged and the function works
 * without a node.
 *
 * @param device The function. A node that it already has is kept.
 */
__EXTERN void
PciAcpiNodeFind(
    _InOut_ struct PciDevice* device);

/**
 * @brief Runs _PS0 of the function's node. Called by the power step of the PCI bus alone
 * (power.c), before the function has a driver. Waits for the AML thread.
 *
 * @return OS_EOK when the method ran. OS_ENOENT when the function has no node or the node
 *         no _PS0. Another error when the method failed, which is logged.
 */
__EXTERN oserr_t
PciAcpiNodePowerOn(
    _In_ const struct PciDevice* device);

/**
 * @brief Records that the driver has prepared the function. Does nothing for a
 * function without a node.
 */
__EXTERN void
PciAcpiNodePrepare(
    _InOut_ struct PciDevice* device);

/**
 * @brief Records that the driver stops the function, and refuses it while the
 * function works as a controller. Does nothing for a function without a node.
 *
 * @return OS_EOK, or OS_EBUSY until the driver has disabled the controller.
 */
__EXTERN oserr_t
PciAcpiNodeStop(
    _InOut_ struct PciDevice* device);

/**
 * @brief OSIOCTLREQUEST_CONTROLLER_ENABLE and OSIOCTLREQUEST_CONTROLLER_DISABLE: the
 * function works as the controller of its node's path. After an enable, the ACPI
 * device bus releases the devices that waited for it, from a job.
 *
 * Only DEVICE_CONTROLLER_I2C is accepted. The interrupt pins of a GPIO controller
 * are found through the _CRS of its ACPI device, and the node of a PCI function has
 * no _CRS that deviced reads.
 *
 * @param device    The function.
 * @param principal The process of the driver, verified by the device manager.
 * @param request   One of the two requests.
 * @param buffer    A struct DeviceControllerRequest.
 * @param length    The size of the buffer.
 * @return OS_ENOTSUPPORTED for a function without a node or another kind. OS_EBUSY
 *         for an enable before DevicePrepare. Otherwise see DmControllerControlAcpi.
 */
__EXTERN oserr_t
PciAcpiNodeController(
    _InOut_ struct PciDevice*   device,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _In_    void*               buffer,
    _In_    size_t              length);

/**
 * @brief OSIOCTLREQUEST_ACPI_EVALUATE: evaluates one object of the node for the
 * driver, with the limits of ddk/devices/acpi_evaluate.h. Waits for the AML thread.
 *
 * @param device The function.
 * @param buffer A struct DeviceAcpiEvaluateRequest, answered in place.
 * @param length The size of the buffer.
 * @return OS_EOK. OS_ENOTSUPPORTED for a function without a node. OS_EINVALPARAMS
 *         for a bad buffer. OS_EBUSY while another evaluation of the function runs.
 *         Otherwise the error of the check or of the evaluation.
 */
__EXTERN oserr_t
PciAcpiNodeEvaluate(
    _InOut_ struct PciDevice* device,
    _InOut_ void*             buffer,
    _In_    size_t            length);

/**
 * @brief Ends the controller that the function's driver left when its process ended,
 * so no device is told to use it any more. The function is stopped afterwards and
 * keeps its node for the next driver.
 */
__EXTERN void
PciAcpiNodeDriverLost(
    _InOut_ struct PciDevice* device);

/**
 * @brief Ends the controller of the function and frees the node, because the
 * function is no longer published. The device manager must have ended every request
 * of the driver before.
 *
 * @return OS_EOK, or OS_EBUSY when the controller record is still in use. The node
 *         stays then, and the call can be repeated.
 */
__EXTERN oserr_t
PciAcpiNodeRemove(
    _InOut_ struct PciDevice* device);

#endif //!__DEVICED_BUS_PCI_ACPI_NODE_H__
