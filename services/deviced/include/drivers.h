/**
 * Copyright 2021, Philip Meulengracht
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
 * The driver manifest as deviced stores it, the identity a device is matched
 * by, and the questions bus code asks about the list of drivers. The functions
 * that build and search the list are declared in core/drivers-private.h and
 * are for the files in core/ only.
 */

#ifndef __DEVICED_DRIVERS_H__
#define __DEVICED_DRIVERS_H__

#include <os/osdefs.h>
#include <ds/mstring.h>
#include <ds/list.h>
#include <os/types/capabilities.h>
#include <driver-windows.h>

struct DriverProduct {
    element_t ListHeader;
    uint32_t  Id;
};

struct DriverVendor {
    element_t ListHeader;
    uint32_t  Id;
    list_t    Products;
};

struct DriverResource {
    element_t ListHeader;
    int       Type;
    uintptr_t Base;
    size_t    Length;
};

struct DriverCompatible {
    element_t ListHeader;
    char*     Name;
};

// Most clock routes one driver manifest may declare.
#define DRIVER_MAX_CLOCK_ROUTES           4

// Most entries of "controller-compatibles" one driver manifest may declare.
#define DRIVER_MAX_CONTROLLER_COMPATIBLES 4

// Longest compatible string of the controller keys, including its terminator.
#define DRIVER_CONTROLLER_COMPATIBLE_MAX  64

/**
 * @brief One entry of the manifest key "clock-routes".
 *
 * Consumers name a clock as cell Clock of the enabled firmware node whose
 * compatible list holds Compatible. The driver controls the same clock as its
 * own clock number ControllerClock.
 */
struct DriverClockRoute {
    char     Compatible[DRIVER_CONTROLLER_COMPATIBLE_MAX];
    uint32_t Clock;
    uint32_t ControllerClock;
};

/**
 * @brief The manifest keys deviced uses when the driver enables its device as
 * a GPIO or clock controller (DeviceControllerEnable).
 *
 * Compatibles holds CompatibleCount entries of "controller-compatibles": when
 * there are any, a child of a client node is a controller node of the device
 * only when its compatible list holds one of them. ClockRoutes holds
 * ClockRouteCount entries of "clock-routes". Both live in the trusted
 * manifest, so a driver can never name nodes or clocks itself.
 */
struct DriverControllerManifest {
    uint32_t                CompatibleCount;
    char                    Compatibles[DRIVER_MAX_CONTROLLER_COMPATIBLES][DRIVER_CONTROLLER_COMPATIBLE_MAX];
    uint32_t                ClockRouteCount;
    struct DriverClockRoute ClockRoutes[DRIVER_MAX_CLOCK_ROUTES];
};

/**
 * @brief Driver matching data, resources and requested initial capabilities
 * parsed from trusted installed driver configuration.
 * The configuration owns the entries in Vendors, Compatibles, AcpiIds and
 * Resources, including the product lists and the strings. Compatibles holds
 * the key "compatibles" (Device Tree), AcpiIds the key "acpi-ids" (ACPI _HID
 * and _CID strings), both as struct DriverCompatible. Controller holds the
 * keys "controller-compatibles" and "clock-routes", RegisterWindows the key
 * "register-windows".
 */
struct DriverConfiguration {
    Capabilities_t                  Capabilities;
    uint32_t                        Class;
    uint32_t                        Subclass;
    list_t                          Vendors;
    list_t                          Compatibles;
    list_t                          AcpiIds;
    list_t                          Resources;
    struct DriverControllerManifest Controller;
    struct DriverRegisterWindows    RegisterWindows;
};

/**
 * @brief Which firmware described a device, and so which of its identifiers
 * select a driver. The zero value is the numeric bus identity.
 */
enum DriverIdentityKind {
    // A bus device (PCI, USB or a fixed device): matched by vendor and
    // product, or by class and subclass.
    DriverIdentityBus = 0,
    // A Device Tree device (PlatformDevice_t): matched by its compatible
    // strings against the manifest key "compatibles".
    DriverIdentityPlatform,
    // An ACPI namespace device (AcpiDevice_t): matched by its _HID and _CID
    // strings against the manifest key "acpi-ids".
    DriverIdentityAcpi
};

/**
 * @brief Device identifiers used to select a driver. Kind selects which of
 * them are used. FirmwareIds must remain valid while the identification is
 * used for matching.
 */
struct DriverIdentification {
    enum DriverIdentityKind Kind;

    // For DriverIdentityPlatform and DriverIdentityAcpi: the bounded,
    // NUL-separated list of names supplied by firmware, in preference order.
    // That is the compatible list of a Device Tree node, or the _HID followed
    // by each _CID of an ACPI device. The length counts bytes in the complete
    // list, including each string terminator. The numeric fields below may be
    // unset for these kinds and are never used as a fallback.
    const char*             FirmwareIds;
    size_t                  FirmwareIdLength;

    // For DriverIdentityBus: vendor/product identifiers or the class/subclass
    // pair. A zero vendor ID or an all-zero class pair means that identity was
    // not supplied.
    uint32_t                VendorId;
    uint32_t                ProductId;

    uint32_t                Class;
    uint32_t                Subclass;
};

/**
 * @brief Checks whether any known driver configuration matches a device.
 * Nothing is started or queued. Takes the driver list lock, so the caller
 * must not hold a lock that the driver list code takes after it.
 *
 * @param identification The identifiers used to find a match.
 * @return Nonzero when at least one known driver matches.
 */
__EXTERN int
DmDriverAnyMatches(
    _In_ const struct DriverIdentification* identification);

/**
 * @brief Copy the controller keys from the manifest of the driver with this
 * service endpoint.
 *
 * The endpoint is the one a device record holds for its assigned driver
 * (DmDeviceGetDriver). Only drivers that reported their endpoint are found.
 * Takes only a lock that is never held while another lock is taken, so it may
 * be called with a bus lock and the dependency lock held. The manifest of a
 * started driver never changes, so the copy stays correct.
 *
 * @param driverHandle Service endpoint of the driver.
 * @param manifest Receives the copy. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a missing pointer, or OS_ENOENT when no
 *         started driver has this endpoint.
 */
__EXTERN oserr_t
DmDriverControllerManifest(
    _In_  uuid_t                           driverHandle,
    _Out_ struct DriverControllerManifest* manifest);

/**
 * @brief Initializes discovery and queues ramdisk discovery and device matching.
 * Call once before using the discovery list. Both jobs run asynchronously.
 */
__EXTERN void
DmDriversInitialize(void);

/**
 * The events drivers send to deviced, such as the protocols a device offers.
 * ServiceInitialize registers the table on deviced's client.
 */
struct ctt_driver_client_events;
extern const struct ctt_driver_client_events g_dmDriverEvents;

/**
 * The events processd sends to deviced: the exit of a driver process.
 * ServiceInitialize registers the table on deviced's client, which is the
 * client that spawns the drivers.
 */
struct sys_process_client_events;
extern const struct sys_process_client_events g_dmProcessEvents;

#endif //!__DEVICED_DRIVERS_H__
