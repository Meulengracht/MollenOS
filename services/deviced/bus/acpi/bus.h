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
 * The ACPI device bus (docs/acpi-device-bus-design.md, stages B1 to B3). It
 * publishes one device for each device of the ACPI namespace that has a
 * _HID and is present, lets drivers bind to them by their "acpi-ids", and
 * answers the requests of each from its _CRS. See bus.c and device.c.
 *
 * Only built in builds with ACPI support.
 */

#ifndef __DEVICED_BUS_ACPI_BUS_H__
#define __DEVICED_BUS_ACPI_BUS_H__

#include <os/osdefs.h>
#include <startup.h>

/**
 * @brief Publishes the devices of the ACPI namespace. A startup step that
 * runs after the namespace step and the PCI step.
 *
 * The first call asks the AML thread for the list of namespace devices
 * (AcpiNamespaceListDevices), with the _CRS resources of each device it
 * publishes. It publishes a root device "ACPI namespace" and below it each
 * device the list marks published or kernel managed, with the bus
 * operations of device.c, and logs the result. Then it registers the DMA
 * route of each device and enables binding for every published device that
 * is not kernel managed. Later calls report the result of the first call,
 * or try the registration and binding again when they failed for a reason
 * that may pass.
 *
 * @param result Caller-provided storage. Complete when the devices are
 *               published and binding is enabled, or when ACPI is not the
 *               primary firmware or the system has no namespace. Retry when
 *               the firmware query, the DMA registration or the binding must
 *               be tried again. Failed when the namespace step failed, the
 *               list could not be made, the root could not be published, or
 *               binding failed for good. Failures are logged.
 */
__EXTERN void
AcpiBusEnumerate(
    _Out_ struct DmStartupResult* result);

/**
 * The answer of AcpiBusListsId.
 */
enum AcpiBusIdAnswer {
    // The bus has not walked the namespace yet. Ask on a later startup
    // attempt.
    AcpiBusIdNotKnownYet,
    // A published device has one of the IDs, as its _HID or a _CID.
    AcpiBusIdListed,
    // No published device has one, or there is no bus: ACPI is not the
    // primary firmware, the system has no namespace, or the walk failed.
    AcpiBusIdNotListed
};

/**
 * @brief Tells whether the namespace lists a device with one of the IDs.
 * Used by the fixed legacy devices (bus/legacy/fixed.c), so a device the
 * namespace describes is not registered a second time (D27).
 *
 * @param ids   The IDs to look for, each compared with case.
 * @param count The number of entries in ids.
 * @return See enum AcpiBusIdAnswer.
 */
__EXTERN enum AcpiBusIdAnswer
AcpiBusListsId(
    _In_ const char* const* ids,
    _In_ uint32_t           count);

struct AcpiBusDevice;
struct AcpiNode;

/**
 * @brief The number of devices of the walk, published or not. Zero before
 * the walk. connections.c walks the devices with it.
 */
__EXTERN uint32_t
AcpiBusDeviceCount(void);

/**
 * @brief The context of device index of the walk.
 *
 * @return The context, or NULL when the device is not published.
 */
__EXTERN struct AcpiBusDevice*
AcpiBusDeviceAt(
    _In_ uint32_t index);

/**
 * @brief Tells whether the bus lets drivers bind: every device is published, its DMA
 * route is registered and binding is enabled. The job that releases waiting devices
 * asks before it binds one (connections.c).
 *
 * @return Nonzero when it does.
 */
__EXTERN int
AcpiBusBindingIsEnabled(void);

/**
 * @brief The nearest device above device index that is published. A device
 * whose publication failed is passed by, so its children are still published.
 *
 * @return The index of that device, or ACPI_NODE_NONE when there is none.
 */
__EXTERN uint32_t
AcpiBusPublishedParent(
    _In_ uint32_t index);

/**
 * @brief Finds a published or kernel-managed device by its path.
 *
 * @param path Namespace path with padded segments.
 * @return The device in the list of the walk, or NULL.
 */
__EXTERN const struct AcpiNode*
AcpiBusFindNode(
    _In_ const char* path);

#endif //!__DEVICED_BUS_ACPI_BUS_H__
