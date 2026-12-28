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
 * The connections of the devices of the ACPI device bus (stage N3 of
 * docs/acpi-input-design.md): the GPIO and serial bus controllers their _CRS
 * names, and what follows from them.
 *
 *   Waiting (I6)      A device waits, published and unbound, while one of
 *                     its I2C connections names a path that no driver has
 *                     enabled as an I2C controller, or one of its GpioInt
 *                     connections has a route that is not known yet.
 *                     GpioIo, SPI and UART connections never make a device
 *                     wait. The decision for each controller is
 *                     DmWaitingForController (dependency/consumer/waiting.c),
 *                     the waiting code the Device Tree platform uses too.
 *   Controllers       A device of this bus enables itself as a GPIO or I2C
 *                     controller with DeviceControllerEnable. Its record is
 *                     keyed by its path (DmControllerControlAcpi). A PCI
 *                     function does the same for the path of its ACPI node, as
 *                     an I2C controller (bus/pci/acpi-node.c).
 *   Release           After an enable, a job walks every waiting device. It
 *                     asks the GPIO controllers for the routes of the
 *                     GpioInt pins that have a controller now, logs one line
 *                     per device it changed, and binds the devices that wait
 *                     for nothing any more. The driver of a PCI function may
 *                     enable its controller while this bus is still being
 *                     published. The job does nothing then, and bus.c queues it
 *                     again once binding is enabled. The job starts without a lock,
 *                     once the enable request of the controller's driver
 *                     has returned, so that driver can answer. It then
 *                     takes the lock of one device while it updates that
 *                     device. The route request to the GPIO driver (up to
 *                     DM_CONTROLLER_CALL_DEADLINE_MS, 1000 ms, per pin)
 *                     runs with that lock and the GPIO
 *                     controller's operation lock held, and without the
 *                     dependency lock. That relies on the rule of every
 *                     GPIO driver: its handlers never call deviced
 *                     (contracts/gpio.gr), so the request can't wait for
 *                     these locks.
 *   Routes (I8, I10)  A routed pin is the interrupt resource of the GPIO
 *                     controller's device that its driver names. The line
 *                     the kernel gets takes the GSIV of that resource and
 *                     the trigger chosen in __RoutedPinFlags and
 *                     __RoutedLineFlags. A pin without
 *                     a route gets no line, with one log line (I14). A pin
 *                     that two devices name gets no line for either, as
 *                     its PDC pin can't be shared
 *                     (AcpiConnectionsRefuseSharedPins). A device that names
 *                     its own pin in several routes keeps the first route,
 *                     and its later routes for the pin get no line.
 *   The request       OSIOCTLREQUEST_DEVICE_CONNECTIONS answers one
 *                     connection, with the controller's device and driver
 *                     once it is enabled, and the GSIVs of the Interrupt
 *                     descriptors of _CRS.
 *
 * Locks: the device lock, then the operation lock of a GPIO controller, then
 * the dependency lock, as everywhere in deviced. The dependency lock is held
 * only for short sections and never across a request to a driver. The job
 * takes the lock of one device at a time.
 */

#include <bus/acpi/bus.h>
#include <bus/acpi/device.h>
#include <ddk/devices/connections.h>
#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <dependency/controller/controller.h>
#include <dependency/controller/gpio.h>
#include <dependency/owners.h>
#include <devices.h>
#include <os/usched/job.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The prefix left out of the controller paths in the line of waiting devices.
#define __SYSTEM_BUS_PREFIX     "\\_SB_."
#define __SYSTEM_BUS_PREFIX_LEN 6

// The length of a route line. It names a device, a controller path per
// GpioInt pin and the controller it still waits for.
#define __ROUTE_LINE_LENGTH 400

/******************************************************************************
 * The trigger of a routed line (I10).
 *****************************************************************************/

// The one place that chooses how a routed GpioInt pin is used: the flags the
// GPIO controller's driver sets its hardware up for (interrupt_connect), and
// the flags of the line the kernel gets.
//
// I10 was first decided on 2026-12-14 as Linux's rule, a level pin as a
// level line. The owner changed it the same day to "Edge line now, read
// until empty": a level line stays asserted until the device's driver has
// read the device over I2C, and Vali had no way to keep a line masked for that
// long (Linux uses a one-shot threaded interrupt for it). One-shot lines exist
// since 2026-12-21 (docs/interrupt-oneshot-design.md), and the I2C HID driver uses
// one for the level line of an Interrupt descriptor. The rule for a routed pin
// stayed as it was: it is used through its edge. A level-low pin is used as a
// falling-edge pin and a level-high pin as a rising-edge pin. The driver of the
// device reads until it has no report left. The GPIO controller's driver turns a
// falling or a dual edge into a rising edge for the GIC, as
// qcom_pdc_gic_set_type in Linux does, so the line is always edge triggered
// and active high. That is also what GIO0._CRS says for these lines on the
// Zenbook.
static uint32_t
__RoutedPinFlags(
    _In_ const struct AcpiConnection* connection)
{
    return connection->Flags & ~DEVICE_CONNECTION_GPIO_LEVEL;
}

// A routed line is never shareable, whatever the pin says: two devices
// can't share one routed pin, and a device gets one route per pin
// (AcpiConnectionsRefuseSharedPins), so the line has one user.
static uint32_t
__RoutedLineFlags(
    _In_ const struct AcpiConnection* connection)
{
    _CRT_UNUSED(connection);
    return INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED;
}

/******************************************************************************
 * The routes and the waits of one device.
 *****************************************************************************/

oserr_t
AcpiConnectionsInitialize(
    _InOut_ struct AcpiBusDevice* device)
{
    const struct AcpiResources* resources = &device->Node->Resources;
    uint32_t                    count = 0;

    for (uint32_t i = 0; i < resources->ConnectionCount; i++) {
        if (resources->Connections[i].Kind == AcpiConnectionGpioInterrupt) {
            count++;
        }
    }

    device->RouteCount = 0;
    device->Routes = NULL;
    if (count == 0) {
        return OS_EOK;
    }

    device->Routes = calloc(count, sizeof(struct AcpiBusRoute));
    if (device->Routes == NULL) {
        ERROR("acpi: no memory for the %u GpioInt routes of %s", count, device->Node->Description.Path);
        return OS_EOOM;
    }
    for (uint32_t i = 0; i < resources->ConnectionCount; i++) {
        if (resources->Connections[i].Kind == AcpiConnectionGpioInterrupt) {
            device->Routes[device->RouteCount].Connection = i;
            device->RouteCount++;
        }
    }
    return OS_EOK;
}

// The connection of a route.
static const struct AcpiConnection*
__RouteConnection(
    _In_ const struct AcpiBusDevice* device,
    _In_ const struct AcpiBusRoute*  route)
{
    return &device->Node->Resources.Connections[route->Connection];
}

// The controller kind a connection waits for, or 0 when it never waits.
static uint32_t
__WaitKind(
    _In_ const struct AcpiConnection* connection)
{
    switch (connection->Kind) {
        case AcpiConnectionI2c:           return DEVICE_CONTROLLER_I2C;
        case AcpiConnectionGpioInterrupt: return DEVICE_CONTROLLER_GPIO;
        default:                          return 0;
    }
}

// Tells whether one connection keeps the device waiting. An I2C connection
// waits for its controller, a GpioInt connection for the answer about its
// route. The dependency lock must be held.
static int
__ConnectionWaits(
    _In_ const struct AcpiBusDevice* device,
    _In_ uint32_t                    index)
{
    const struct AcpiConnection* connection = &device->Node->Resources.Connections[index];

    if (connection->Kind == AcpiConnectionI2c) {
        return DmWaitingForController(connection->ControllerPath, DEVICE_CONTROLLER_I2C);
    }
    if (connection->Kind != AcpiConnectionGpioInterrupt) {
        return 0;
    }
    for (uint32_t i = 0; i < device->RouteCount; i++) {
        if (device->Routes[i].Connection == index) {
            return device->Routes[i].State == AcpiRouteNotAsked;
        }
    }
    return 0;
}

// The index of the first connection that keeps the device waiting, or
// UINT32_MAX. The dependency lock must be held.
static uint32_t
__FirstWait(
    _In_ const struct AcpiBusDevice* device)
{
    for (uint32_t i = 0; i < device->Node->Resources.ConnectionCount; i++) {
        if (__ConnectionWaits(device, i)) {
            return i;
        }
    }
    return UINT32_MAX;
}

// The number of connections that keep the device waiting. The dependency lock must
// be held.
static uint32_t
__CountWaits(
    _In_ const struct AcpiBusDevice* device)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < device->Node->Resources.ConnectionCount; i++) {
        count += __ConnectionWaits(device, i) != 0;
    }
    return count;
}

// The number of connections that can keep the device waiting: its I2C connections,
// and its GpioInt pins without the refused ones (AcpiConnectionsRefuseSharedPins).
static uint32_t
__CountWaitable(
    _In_ const struct AcpiBusDevice* device)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < device->Node->Resources.ConnectionCount; i++) {
        count += device->Node->Resources.Connections[i].Kind == AcpiConnectionI2c;
    }
    for (uint32_t i = 0; i < device->RouteCount; i++) {
        count += device->Routes[i].State == AcpiRouteNotAsked;
    }
    return count;
}

int
AcpiConnectionsMustWait(
    _InOut_ struct AcpiBusDevice* device)
{
    uint32_t first;

    if (device->Node->Role != AcpiNodePublished) {
        return 0;
    }

    // The driver of a PCI function may have enabled a controller before this. The first
    // pass of the release job then sees that one is missing no more, and logs what the
    // device still waits for.
    device->WaitCount = __CountWaitable(device);

    DmDependencyLock();
    first = __FirstWait(device);
    DmDependencyUnlock();

    device->Consumer.Binding = first != UINT32_MAX ? DmConsumerBindingWaiting : DmConsumerBindingAllowed;
    return first != UINT32_MAX;
}

// Tells whether two GpioInt connections name the same pin of the same
// controller. Connections without a controller path never match.
static int
__SamePin(
    _In_ const struct AcpiConnection* first,
    _In_ const struct AcpiConnection* second)
{
    return first->ControllerPath[0] != '\0' && first->FirstPin == second->FirstPin &&
           strcmp(first->ControllerPath, second->ControllerPath) == 0;
}

// Refuses every route of the pin that route names, on every device, and
// logs one line with the devices. Called while the bus publishes, before
// any driver can send a request, so no lock is needed.
static void
__RefusePin(
    _In_ const struct AcpiBusDevice* owner,
    _In_ const struct AcpiBusRoute*  first)
{
    const struct AcpiConnection* pin = __RouteConnection(owner, first);
    struct AcpiBusDevice*        device;
    const char*                  other = NULL;
    uint32_t                     count = 0;

    for (uint32_t i = 0; i < AcpiBusDeviceCount(); i++) {
        device = AcpiBusDeviceAt(i);
        if (device == NULL) {
            continue;
        }
        for (uint32_t j = 0; j < device->RouteCount; j++) {
            if (!__SamePin(pin, __RouteConnection(device, &device->Routes[j]))) {
                continue;
            }
            device->Routes[j].State = AcpiRouteRefused;
            device->Routes[j].Status = OS_EEXISTS;
            if (device != owner && other == NULL) {
                other = device->Node->Description.Path;
            }
            count++;
        }
    }
    DEBUG("acpi: gpio-int %s pin 0x%x is named %u times, by %s and %s, no device gets a line for it",
          pin->ControllerPath, pin->FirstPin, count, owner->Node->Description.Path, other != NULL ? other : "-");
}

// The number of routes of one device that name a pin.
static uint32_t
__RoutesNamingPin(
    _In_ const struct AcpiBusDevice*  device,
    _In_ const struct AcpiConnection* pin)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < device->RouteCount; i++) {
        count += __SamePin(pin, __RouteConnection(device, &device->Routes[i]));
    }
    return count;
}

// The number of devices that name a pin. A device that names the pin in
// several routes of its own _CRS counts once, as that is still one user of
// the pin.
static uint32_t
__DevicesNamingPin(
    _In_ const struct AcpiConnection* pin)
{
    struct AcpiBusDevice* device;
    uint32_t              count = 0;

    for (uint32_t i = 0; i < AcpiBusDeviceCount(); i++) {
        device = AcpiBusDeviceAt(i);
        if (device == NULL) {
            continue;
        }
        count += __RoutesNamingPin(device, pin) != 0;
    }
    return count;
}

// Tells whether a route of a device names a pin that an earlier route of
// the same device names already.
static int
__NamedEarlier(
    _In_ const struct AcpiBusDevice* device,
    _In_ uint32_t                    index)
{
    const struct AcpiConnection* pin = __RouteConnection(device, &device->Routes[index]);

    for (uint32_t i = 0; i < index; i++) {
        if (__SamePin(pin, __RouteConnection(device, &device->Routes[i]))) {
            return 1;
        }
    }
    return 0;
}

void
AcpiConnectionsRefuseSharedPins(void)
{
    struct AcpiBusDevice*        device;
    const struct AcpiConnection* pin;

    for (uint32_t i = 0; i < AcpiBusDeviceCount(); i++) {
        device = AcpiBusDeviceAt(i);
        if (device == NULL) {
            continue;
        }
        for (uint32_t j = 0; j < device->RouteCount; j++) {
            if (device->Routes[j].State != AcpiRouteNotAsked) {
                continue;
            }

            // Two or more devices name the pin: no device gets a line for
            // it, the repeats of each device included.
            pin = __RouteConnection(device, &device->Routes[j]);
            if (__DevicesNamingPin(pin) > 1) {
                __RefusePin(device, &device->Routes[j]);
                continue;
            }

            // Only this device names the pin. Its first route for the pin
            // keeps it, and the later ones are refused. The pin has one
            // interrupt line and one configuration. A second route would
            // connect the same pin again, and its release would cut the line
            // of the first. Nothing is logged, as the device's own table
            // names the pin this way.
            if (__NamedEarlier(device, j)) {
                device->Routes[j].State = AcpiRouteRefused;
                device->Routes[j].Status = OS_EEXISTS;
            }
        }
    }
}

// The controller of a connection for a log line: the padded path without
// \_SB_., or the path the descriptor writes when it names no object.
static const char*
__ControllerName(
    _In_ const struct AcpiConnection* connection)
{
    const char* path = connection->ControllerPath;

    if (path[0] == '\0') {
        return connection->Controller[0] != '\0' ? connection->Controller : "-";
    }
    if (!strncmp(path, __SYSTEM_BUS_PREFIX, __SYSTEM_BUS_PREFIX_LEN)) {
        return path + __SYSTEM_BUS_PREFIX_LEN;
    }
    return path;
}

void
AcpiConnectionsDescribeWaits(
    _In_  const struct AcpiBusDevice* device,
    _Out_ char*                       text,
    _In_  size_t                      size)
{
    const struct AcpiResources* resources = &device->Node->Resources;
    size_t                      used = 0;
    int                         written;

    text[0] = '\0';
    DmDependencyLock();
    for (uint32_t i = 0; i < resources->ConnectionCount && used < size; i++) {
        if (!__ConnectionWaits(device, i)) {
            continue;
        }
        written = snprintf(&text[used], size - used, "%s%s", used != 0 ? "," : "",
                           __ControllerName(&resources->Connections[i]));
        if (written < 0 || (size_t)written >= size - used) {
            break;
        }
        used += (size_t)written;
    }
    DmDependencyUnlock();
}

/******************************************************************************
 * The request of a driver.
 *****************************************************************************/

// The kind of a kept connection on the wire.
static uint32_t
__WireKind(
    _In_ enum AcpiConnectionKind kind)
{
    switch (kind) {
        case AcpiConnectionGpioInterrupt: return DeviceConnectionGpioInterrupt;
        case AcpiConnectionGpioIo:        return DeviceConnectionGpioIo;
        case AcpiConnectionI2c:           return DeviceConnectionI2c;
        case AcpiConnectionSpi:           return DeviceConnectionSpi;
        case AcpiConnectionUart:          return DeviceConnectionUart;
    }
    return DeviceConnectionNone;
}

// Fills one connection. The controller's IDs come from its record, once a
// driver enabled it for the connection's kind. The dependency lock must be
// held.
static void
__DescribeConnection(
    _In_  const struct AcpiBusDevice* device,
    _In_  uint32_t                    index,
    _Out_ struct DeviceConnection*    answer)
{
    const struct AcpiConnection* connection = &device->Node->Resources.Connections[index];
    uint32_t                     kind = connection->Kind == AcpiConnectionGpioIo ? DEVICE_CONTROLLER_GPIO :
                                        __WaitKind(connection);
    oserr_t                      status;

    answer->Kind = __WireKind(connection->Kind);
    answer->Flags = connection->Flags;
    answer->FirstPin = connection->FirstPin;
    answer->PinCount = connection->PinCount;
    answer->Pull = connection->Pull;
    answer->Address = connection->Address;
    answer->Speed = connection->Speed;
    answer->InterruptIndex = DEVICE_CONNECTION_NO_INTERRUPT;
    answer->ControllerId = UUID_INVALID;
    answer->ControllerDriver = UUID_INVALID;
    memcpy(answer->Controller, connection->ControllerPath, sizeof(answer->Controller));

    if (kind != 0 && connection->ControllerPath[0] != '\0') {
        status = DmControllerAcpiTarget(connection->ControllerPath, kind, &answer->ControllerId,
                                        &answer->ControllerDriver);
        if (status != OS_EOK) {
            answer->ControllerId = UUID_INVALID;
            answer->ControllerDriver = UUID_INVALID;
        }
    }

    for (uint32_t i = 0; i < device->RouteCount; i++) {
        if (device->Routes[i].Connection == index && device->Routes[i].State == AcpiRouteRouted) {
            answer->InterruptIndex = device->Node->Resources.InterruptCount + i;
        }
    }
}

oserr_t
AcpiConnectionsQuery(
    _In_    struct AcpiBusDevice* device,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    const struct AcpiNode*           node = device->Node;
    struct DeviceConnectionsRequest* request = buffer;
    struct DeviceConnectionsRequest  answer = { 0 };

    // A driver that sends bad requests in a loop gets one warning.
    if (request == NULL || length != sizeof(*request) || request->Version != DEVICE_CONNECTIONS_VERSION) {
        if (device->RequestLog == AcpiBusRequestLogQuiet) {
            WARNING("acpi: %s got a connections request %p of length %zu and version %u, later ones are not logged",
                    node->Description.Path, buffer, length, request != NULL ? request->Version : 0);
            device->RequestLog = AcpiBusRequestLogBadShown;
        }
        return OS_EINVALPARAMS;
    }

    if (request->Index != DEVICE_CONNECTIONS_DEVICE && request->Index >= node->Resources.ConnectionCount) {
        TRACE("acpi: %s has %u connections, connection %u was asked for", node->Description.Path,
              node->Resources.ConnectionCount, request->Index);
        return OS_ENOENT;
    }

    answer.Version = DEVICE_CONNECTIONS_VERSION;
    answer.Index = request->Index;
    answer.ConnectionCount = node->Resources.ConnectionCount;
    answer.InterruptCount = node->Resources.InterruptCount;
    for (uint32_t i = 0; i < node->Resources.InterruptCount && i < DEVICE_CONNECTIONS_MAX_LINES; i++) {
        answer.Gsivs[i] = node->Resources.Interrupts[i].Gsiv;
    }

    if (request->Index != DEVICE_CONNECTIONS_DEVICE) {
        DmDependencyLock();
        __DescribeConnection(device, request->Index, &answer.Connection);
        DmDependencyUnlock();
    }
    *request = answer;
    return OS_EOK;
}

/******************************************************************************
 * Routed lines.
 *****************************************************************************/

struct AcpiBusRoute*
AcpiConnectionsRoutedLine(
    _In_ struct AcpiBusDevice* device,
    _In_ uint32_t              index)
{
    uint32_t route = index - device->Node->Resources.InterruptCount;

    if (index < device->Node->Resources.InterruptCount || route >= device->RouteCount ||
        device->Routes[route].State != AcpiRouteRouted) {
        return NULL;
    }
    return &device->Routes[route];
}

oserr_t
AcpiConnectionsConnectLine(
    _In_    struct AcpiBusDevice* device,
    _InOut_ struct AcpiBusRoute*  route)
{
    const struct AcpiConnection* connection = __RouteConnection(device, route);
    oserr_t                      status;

    if (route->Line == AcpiRouteLineConnected) {
        return OS_EOK;
    }

    // A disconnect that failed left the pin in a state nobody knows. It is
    // disconnected first, so the connect starts from an idle pin and the
    // controller counts the pin once.
    if (route->Line == AcpiRouteLineUnknown) {
        status = AcpiConnectionsDisconnectLine(device, route);
        if (status != OS_EOK) {
            return status;
        }
    }

    // The request takes the locks it needs and holds none across the wait.
    status = DmGpioInterruptConnectAcpi(connection->ControllerPath, connection->FirstPin,
                                        __RoutedPinFlags(connection), route->Gsiv);
    if (status != OS_EOK) {
        // A driver that retries its reservation gets one line.
        if (route->Log == AcpiRouteLogQuiet) {
            ERROR("acpi: %s pin 0x%x of %s could not be connected to GSIV %u (%u)", connection->ControllerPath,
                  connection->FirstPin, device->Node->Description.Path, route->Gsiv, status);
            route->Log = AcpiRouteLogErrorShown;
        }
        return status;
    }
    route->Line = AcpiRouteLineConnected;
    return OS_EOK;
}

oserr_t
AcpiConnectionsDisconnectLine(
    _In_    struct AcpiBusDevice* device,
    _InOut_ struct AcpiBusRoute*  route)
{
    const struct AcpiConnection* connection = __RouteConnection(device, route);
    oserr_t                      status;

    status = DmGpioInterruptDisconnectAcpi(connection->ControllerPath, connection->FirstPin);
    if (status != OS_EOK && status != OS_ENOTCONNECTED) {
        if (route->Log == AcpiRouteLogQuiet) {
            ERROR("acpi: %s pin 0x%x of %s could not be disconnected (%u)", connection->ControllerPath,
                  connection->FirstPin, device->Node->Description.Path, status);
            route->Log = AcpiRouteLogErrorShown;
        }
        route->Line = AcpiRouteLineUnknown;
        return status;
    }
    route->Line = AcpiRouteLineIdle;
    return OS_EOK;
}

/******************************************************************************
 * Controllers and the release of waiting devices.
 *****************************************************************************/

// Appends to a route line. A line that is full is cut.
static void
__Append(
    _InOut_ char*       line,
    _In_    size_t      size,
    _In_    const char* format,
    ...)
{
    size_t  used = strlen(line);
    va_list arguments;

    if (used + 1 >= size) {
        return;
    }
    va_start(arguments, format);
    vsnprintf(&line[used], size - used, format, arguments);
    va_end(arguments);
}

// What came of asking for one route.
enum __RouteAnswer {
    // The GPIO controller is not enabled, nothing was asked.
    __RouteNotAsked,
    // The route is known now: routed, or refused for good.
    __RouteAnswered,
    // The request failed for a reason that may pass (a timeout, a driver
    // that is gone). The route stays not asked, and the next enable of a
    // controller asks again.
    __RouteTemporaryFailure
};

// Asks the GPIO controller for the route of one pin and records the answer.
// Only the driver's OS_ENOTSUPPORTED, and a resource the controller's device
// does not have, refuse the route for good. Call without the dependency
// lock: the request to the driver takes the locks it needs.
static enum __RouteAnswer
__AskRoute(
    _In_    struct AcpiBusDevice* device,
    _InOut_ struct AcpiBusRoute*  route)
{
    const struct AcpiConnection* connection = __RouteConnection(device, route);
    const struct AcpiNode*       controller;
    uint32_t                     resource;
    int                          waits;
    oserr_t                      status;

    DmDependencyLock();
    waits = DmWaitingForController(connection->ControllerPath, DEVICE_CONTROLLER_GPIO);
    DmDependencyUnlock();
    if (waits) {
        return __RouteNotAsked;
    }

    status = DmGpioInterruptRouteAcpi(connection->ControllerPath, connection->FirstPin, connection->Flags,
                                      &resource);
    if (status == OS_EOK) {
        controller = AcpiBusFindNode(connection->ControllerPath);
        if (controller == NULL || resource >= controller->Resources.InterruptCount) {
            status = OS_EPROTOCOL;
        } else {
            route->Gsiv = controller->Resources.Interrupts[resource].Gsiv;
            route->AcpiConform = __RoutedLineFlags(connection);
            route->State = AcpiRouteRouted;
            route->Status = OS_EOK;
            return __RouteAnswered;
        }
    }

    route->Status = status;
    if (status != OS_ENOTSUPPORTED && status != OS_EPROTOCOL) {
        return __RouteTemporaryFailure;
    }
    route->State = AcpiRouteRefused;
    return __RouteAnswered;
}

// Tells whether an earlier connection that keeps the device waiting names the same
// controller for the same kind. The dependency lock must be held.
static int
__WaitNamedEarlier(
    _In_ const struct AcpiBusDevice* device,
    _In_ uint32_t                    index)
{
    const struct AcpiConnection* connections = device->Node->Resources.Connections;

    for (uint32_t i = 0; i < index; i++) {
        if (connections[i].Kind == connections[index].Kind && __ConnectionWaits(device, i) &&
            strcmp(__ControllerName(&connections[i]), __ControllerName(&connections[index])) == 0) {
            return 1;
        }
    }
    return 0;
}

// Logs every controller that a device still waits for, after another one came:
//   acpi: \_SB_.PCI0.I2C1.TPD0 still waits for gpio PCI0.GPI0
//   acpi: \_SB_.MANY still waits for i2c I2C2, gpio GPI0
// at debug level, so the screen shows it. It is the only line there that tells why the
// driver of the device does not start. isNamed says that the route line of this pass
// names a controller already. A single one gets no second line then. Call without the
// dependency lock.
static void
__LogStillWaiting(
    _In_ const struct AcpiBusDevice* device,
    _In_ int                         isNamed)
{
    const struct AcpiResources* resources = &device->Node->Resources;
    char                        line[__ROUTE_LINE_LENGTH];
    uint32_t                    count = 0;

    snprintf(line, sizeof(line), "acpi: %s still waits for", device->Node->Description.Path);
    DmDependencyLock();
    for (uint32_t i = 0; i < resources->ConnectionCount; i++) {
        if (!__ConnectionWaits(device, i) || __WaitNamedEarlier(device, i)) {
            continue;
        }
        __Append(line, sizeof(line), "%s %s %s", count != 0 ? "," : "",
                 resources->Connections[i].Kind == AcpiConnectionI2c ? "i2c" : "gpio",
                 __ControllerName(&resources->Connections[i]));
        count++;
    }
    DmDependencyUnlock();

    if (count > (isNamed ? 1U : 0U)) {
        DEBUG("%s", line);
    }
}

// Asks for every route of a device whose controller is enabled now, and
// tells whether the device still waits. One line per device that changed,
// a route that got no answer included:
//   acpi: \_SB_.ECKB gpio-int GIO0 pin 0x2c0 is GSIV 751 edge high, waits for i2c IC20
//   acpi: \_SB_.PLNP gpio-int GIO0 pin 0x33 has no line (8), binding its driver
//   acpi: \_SB_.ECKB has its controllers, binding its driver
// at debug level while it still waits, so the screen shows it. The line of
// the release goes to the screen too when the device had a line there, and
// to the serial port only otherwise. A device that still waits also gets the line
// of __LogStillWaiting when one of its controllers came since the last pass. Call with the device's lock and without
// the dependency lock, which the route requests take themselves.
static int
__UpdateDevice(
    _InOut_ struct AcpiBusDevice* device)
{
    char                         line[__ROUTE_LINE_LENGTH];
    const struct AcpiConnection* connection;
    struct AcpiBusRoute*         route;
    enum __RouteAnswer           answer;
    uint32_t                     first;
    uint32_t                     waitCount;
    int                          changed = 0;
    int                          controllerCame;

    snprintf(line, sizeof(line), "acpi: %s", device->Node->Description.Path);
    for (uint32_t i = 0; i < device->RouteCount; i++) {
        route = &device->Routes[i];
        if (route->State != AcpiRouteNotAsked) {
            continue;
        }
        answer = __AskRoute(device, route);
        if (answer == __RouteNotAsked) {
            continue;
        }

        changed = 1;
        connection = __RouteConnection(device, route);
        __Append(line, sizeof(line), " gpio-int %s pin 0x%x", __ControllerName(connection), connection->FirstPin);
        if (answer == __RouteTemporaryFailure) {
            __Append(line, sizeof(line), " got no answer (%u), asked again at the next enable,", route->Status);
        } else if (route->State == AcpiRouteRouted) {
            __Append(line, sizeof(line), " is GSIV %u %s high,", route->Gsiv,
                     (route->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) ? "level" : "edge");
        } else {
            __Append(line, sizeof(line), " has no line (%u),", route->Status);
        }
    }

    DmDependencyLock();
    first = __FirstWait(device);
    waitCount = __CountWaits(device);
    DmDependencyUnlock();
    controllerCame = waitCount < device->WaitCount;
    device->WaitCount = waitCount;
    if (first != UINT32_MAX) {
        connection = &device->Node->Resources.Connections[first];
        if (changed) {
            __Append(line, sizeof(line), " waits for %s %s",
                     connection->Kind == AcpiConnectionI2c ? "i2c" : "gpio", __ControllerName(connection));
            DEBUG("%s", line);
            device->WaitLog = AcpiBusWaitLogScreen;
        }
        if (controllerCame) {
            // The device has a line on the screen now, so its release goes there too.
            __LogStillWaiting(device, changed);
            device->WaitLog = AcpiBusWaitLogScreen;
        }
        return 1;
    }

    __Append(line, sizeof(line), "%s binding its driver", changed ? "" : " has its controllers,");
    if (device->WaitLog == AcpiBusWaitLogScreen) {
        DEBUG("%s", line);
    } else {
        NOTICE("%s", line);
    }
    return 0;
}

// The job that releases waiting devices after a controller was enabled.
// It starts without a lock. Each device is handled under its own lock. The
// route requests to the GPIO driver run with that lock and the operation
// lock of the GPIO controller, and the dependency lock is taken only for
// short checks. That is safe because a GPIO driver's handlers never call
// deviced. Binding starts after the device's lock is given back, as it may
// start the driver. Two jobs may run at once: each device is updated under its lock,
// and a device that one job released is passed by the other.
static void
__ReleaseWaiting(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct AcpiBusDevice* device;
    int                   waits;
    oserr_t               status;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    // No device may get a driver before the DMA routes of the bus are registered.
    // bus.c queues this job again after that.
    if (!AcpiBusBindingIsEnabled()) {
        return;
    }

    for (uint32_t i = 0; i < AcpiBusDeviceCount(); i++) {
        device = AcpiBusDeviceAt(i);
        if (device == NULL) {
            continue;
        }

        usched_mtx_lock(&device->Lock);
        if (device->Consumer.Binding != DmConsumerBindingWaiting) {
            usched_mtx_unlock(&device->Lock);
            continue;
        }
        waits = __UpdateDevice(device);
        if (!waits) {
            device->Consumer.Binding = DmConsumerBindingAllowed;
        }
        usched_mtx_unlock(&device->Lock);
        if (waits) {
            continue;
        }

        status = DmDeviceEnableDriverBinding(*device->DeviceId);
        if (status != OS_EOK) {
            WARNING("acpi: %s could not be bound after its controllers came (%u)",
                    device->Node->Description.Path, status);
        }
    }
}

void
AcpiConnectionsReleaseWaiting(
    _In_ const char* path)
{
    uuid_t job;

    // Without the job the waiting devices keep waiting until the next enable.
    job = usched_job_queue(__ReleaseWaiting, NULL);
    if (job == UUID_INVALID) {
        ERROR("acpi: the devices waiting for %s could not be released, they keep waiting", path);
    }
}

oserr_t
AcpiConnectionsController(
    _InOut_ struct AcpiBusDevice* device,
    _In_    uuid_t                principal,
    _In_    enum OSIOCtlRequest   request,
    _In_    void*                 buffer,
    _In_    size_t                length)
{
    oserr_t status;

    // As on the platform bus, a controller's device must be prepared, and it
    // stays so while it works as a controller (__AcpiSetStage).
    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE && device->Stage == AcpiBusStageStopped) {
        WARNING("acpi: %s must be prepared before it works as a controller (%u)",
                device->Node->Description.Path, OS_EBUSY);
        return OS_EBUSY;
    }

    DmDependencyLock();
    status = DmControllerControlAcpi(&device->Consumer, device->Node->Description.Path, *device->DeviceId,
                                     principal, request, buffer, length);
    DmControllerCollect();
    DmDependencyUnlock();
    if (status != OS_EOK || request != OSIOCTLREQUEST_CONTROLLER_ENABLE) {
        return status;
    }

    // The driver asked for this enable and waits for its answer, so the
    // route requests go out from a job, once that answer is sent.
    AcpiConnectionsReleaseWaiting(device->Node->Description.Path);
    return OS_EOK;
}
