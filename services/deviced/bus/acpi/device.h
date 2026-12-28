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
 * lines and connections.c its connections, the routes of its GpioInt pins
 * and its waits for the controllers its connections name (stage N3 of
 * docs/acpi-input-design.md). They read the resources that the walk kept
 * from _CRS (firmware/acpi/resources.h) and never call ACPICA. device.c
 * also hands the evaluation of an object of the device to the AML thread
 * (firmware/acpi/evaluate.h).
 *
 * Only built in builds with ACPI support.
 */

#ifndef __DEVICED_BUS_ACPI_DEVICE_H__
#define __DEVICED_BUS_ACPI_DEVICE_H__

#include <bus/acpi/dma.h>
#include <core/interrupt-leases.h>
#include <ddk/devices/resources.h>
#include <dependency/consumer/consumer.h>
#include <driver-windows.h>
#include <device-bus.h>
#include <firmware/acpi/devices.h>
#include <os/usched/mutex.h>

/**
 * The stage a driver moved its device to with DeviceSetStage. The bus
 * switches nothing for it (D22). It only needs to know that the device is
 * prepared before the device works as a controller, and that a controller
 * is not stopped.
 */
enum AcpiBusStage {
    AcpiBusStageStopped = 0,
    AcpiBusStagePrepared,
    AcpiBusStageStarted
};

/**
 * Whether the screen has a line about a waiting device. A device whose
 * route line went to the screen also gets its release there, so the screen
 * never ends on a "waits for" line that is no longer true.
 */
enum AcpiBusWaitLog {
    AcpiBusWaitLogSerial = 0,
    AcpiBusWaitLogScreen
};

/**
 * What the bus knows of the route of one GpioInt pin.
 */
enum AcpiRouteState {
    // No GPIO controller with the path is enabled yet, so nothing was asked.
    AcpiRouteNotAsked = 0,
    // The pin has a line of its own. Gsiv and AcpiConform describe it.
    AcpiRouteRouted,
    // The controller's driver gave no route, or a route the bus can't use.
    // Status says why. The driver of the device gets no line for the pin.
    AcpiRouteRefused
};

/**
 * Whether the hardware between a routed pin and its line is set up: from
 * the reservation of the line by the device's driver until its release.
 * Unknown: a disconnect failed, so the pin may still be set up. The next
 * reservation disconnects it again before it connects it.
 */
enum AcpiRouteLine {
    AcpiRouteLineIdle = 0,
    AcpiRouteLineConnected,
    AcpiRouteLineUnknown
};

/**
 * Whether a failed connect or disconnect of a route was logged. A driver
 * that retries its reservation gets one line.
 */
enum AcpiRouteLog {
    AcpiRouteLogQuiet = 0,
    AcpiRouteLogErrorShown
};

/**
 * Whether a refused register window of the device's driver was logged. A
 * driver that asks again gets no second line.
 */
enum AcpiBusWindowLog {
    AcpiBusWindowLogQuiet = 0,
    AcpiBusWindowLogRefusalShown
};

/**
 * Whether a bad connections request from the device's driver was logged.
 * A driver that repeats it gets one line.
 */
enum AcpiBusRequestLog {
    AcpiBusRequestLogQuiet = 0,
    AcpiBusRequestLogBadShown
};

/**
 * Whether an evaluation of the device's driver runs on the AML thread
 * (OSIOCTLREQUEST_ACPI_EVALUATE). One runs at a time per device. A second
 * request while one runs is answered OS_EBUSY.
 */
enum AcpiBusEvaluation {
    AcpiBusEvaluationIdle = 0,
    AcpiBusEvaluationRunning
};

/**
 * @brief The route of one GpioInt connection of a device. Connection is its
 * index in the kept connections. The routes keep the order of the GpioInt
 * connections, and route r is interrupt line InterruptCount + r of the
 * device. AcpiConform holds the flags of the line the kernel gets.
 */
struct AcpiBusRoute {
    uint32_t            Connection;
    enum AcpiRouteState State;
    oserr_t             Status;
    uint32_t            Gsiv;
    uint32_t            AcpiConform;
    enum AcpiRouteLine  Line;
    enum AcpiRouteLog   Log;
};

/**
 * @brief One published device of the ACPI device bus, the context of its
 * bus operations. Node is the device in the list of the walk, which lives as
 * long as deviced. DeviceId points to its device ID, which publication
 * writes. Lock serializes the requests to the device. Io holds the I/O space
 * of each kept range, created on the first resources request, with Id
 * UUID_INVALID until then. Leases has one entry per interrupt line of the
 * device, NULL when it has none. The shared lease code
 * (core/interrupt-leases.h) keeps them. Dma is the device's DMA route. bus.c
 * writes it once, after publication and before any driver is bound or any DMA
 * route is registered, and it never changes afterwards.
 * Stage is what the driver asked for last. Routes has RouteCount entries, one
 * per GpioInt connection, NULL when it has none, and the leases cover these
 * lines too. Consumer holds the controller record while the device works as a
 * GPIO or I2C controller for others. It has no dependency plan.
 * Consumer.Binding says whether the device waits (I6): for an I2C controller
 * that a connection names and no driver enabled yet, or for the route of a
 * GpioInt pin. connections.c sets and clears it. A kernel-managed device
 * never waits, and never gets a driver either. WaitCount is the number of
 * connections whose controller was missing when connections.c last looked. It
 * starts with every connection that can wait. Windows holds the
 * WindowCount register windows of the bound driver's manifest that deviced
 * registered for it ("register-windows"), handed over after the ranges of
 * _CRS. Evaluation says whether an evaluation for the driver runs. Lock
 * protects everything that changes after publication.
 */
struct AcpiBusDevice {
    const struct AcpiNode*      Node;
    const uuid_t*               DeviceId;
    struct usched_mtx           Lock;
    DeviceIo_t                  Io[ACPI_RESOURCES_MAX_RANGES];
    struct DmInterruptLease*    Leases;
    struct AcpiBusDma           Dma;
    enum AcpiBusStage           Stage;
    enum AcpiBusWaitLog         WaitLog;
    uint32_t                    WaitCount;
    enum AcpiBusRequestLog      RequestLog;
    uint32_t                    RouteCount;
    struct AcpiBusRoute*        Routes;
    struct DmDependencyConsumer Consumer;
    enum AcpiBusWindowLog       WindowLog;
    uint32_t                    WindowCount;
    DeviceIo_t                  Windows[DRIVER_MAX_REGISTER_WINDOWS];
    enum AcpiBusEvaluation      Evaluation;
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
 * @brief The number of interrupt lines of a device: the Interrupt
 * descriptors of _CRS, then one per GpioInt connection.
 */
static inline uint32_t
AcpiBusDeviceLineCount(
    _In_ const struct AcpiBusDevice* device)
{
    return device->Node->Resources.InterruptCount + device->RouteCount;
}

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

/**
 * @brief Releases the interrupt lines that a driver left reserved when its
 * process ended (interrupts.c). Each lease is released as the driver would
 * release it, with the process that holds it (AcpiInterruptControl), which
 * also disconnects the routed GpioInt pin of the line. The kernel has
 * already removed the interrupt groups of the ended process, and its answer
 * that the group is gone (OS_ENOENT) counts as released. Then a routed pin
 * whose earlier disconnect failed, and that no lease holds any more, is
 * disconnected. A lease whose release fails keeps its line and its pin, is
 * logged, and the next lease is released anyway. Called with the device
 * lock held.
 *
 * @param device The device whose driver ended.
 */
__EXTERN void
AcpiInterruptsRelease(
    _InOut_ struct AcpiBusDevice* device);

/**
 * @brief Prepares the routes of a device's GpioInt connections, all not
 * asked yet (connections.c). Called by AcpiBusDeviceInitialize.
 *
 * @return OS_EOK, or OS_EOOM, which is logged.
 */
__EXTERN oserr_t
AcpiConnectionsInitialize(
    _InOut_ struct AcpiBusDevice* device);

/**
 * @brief Decides whether a device that is about to be published must wait
 * for a controller before it goes to a driver (I6), and sets
 * Consumer.Binding. Takes the dependency lock.
 *
 * The rule: a device waits while one of its I2C connections names a path
 * that no working I2C controller has, or one of its GpioInt connections has
 * a route that is not known yet. GpioIo, SPI and UART connections never
 * make it wait. A kernel-managed device never waits.
 *
 * @return Nonzero when the device waits.
 */
__EXTERN int
AcpiConnectionsMustWait(
    _InOut_ struct AcpiBusDevice* device);

/**
 * @brief Refuses every GpioInt pin that more than one published device
 * names on the same GPIO controller (connections.c). A routed pin has one
 * PDC pin, and a disconnect by one driver would cut the line of the other,
 * so neither device gets a line for it. One debug line per such pin names
 * two of the devices. A device that names its own pin in several routes,
 * while no other device names it, counts once: its first route for the pin
 * stays, and its later routes for the pin are refused (OS_EEXISTS) without
 * a log line. Called once, after every device is published and before the
 * waits are decided.
 */
__EXTERN void
AcpiConnectionsRefuseSharedPins(void);

/**
 * @brief Writes what a waiting device waits for into text, for the bus's
 * line of waiting devices: the controllers of its connections that are not
 * ready, as short paths joined by commas ("IC20,GIO0").
 */
__EXTERN void
AcpiConnectionsDescribeWaits(
    _In_  const struct AcpiBusDevice* device,
    _Out_ char*                       text,
    _In_  size_t                      size);

/**
 * @brief OSIOCTLREQUEST_DEVICE_CONNECTIONS (connections.c). Called with the
 * device lock held.
 *
 * @param device The device.
 * @param buffer A struct DeviceConnectionsRequest, answered in place.
 * @param length The size of the buffer.
 * @return OS_EOK. OS_EINVALPARAMS for a bad buffer or version. OS_ENOENT
 *         for an index past the last connection. Failures other than
 *         OS_ENOENT are logged and leave the buffer as it was.
 */
__EXTERN oserr_t
AcpiConnectionsQuery(
    _In_    struct AcpiBusDevice* device,
    _InOut_ void*                 buffer,
    _In_    size_t                length);

/**
 * @brief OSIOCTLREQUEST_CONTROLLER_ENABLE and OSIOCTLREQUEST_CONTROLLER_DISABLE
 * (connections.c): the device works as a GPIO or I2C controller for the
 * devices whose _CRS names its path. After an enable, the devices that
 * waited for it are released from a job. Called with the device lock held.
 *
 * @return See DmControllerControlAcpi, and OS_EBUSY before DevicePrepare.
 */
__EXTERN oserr_t
AcpiConnectionsController(
    _InOut_ struct AcpiBusDevice* device,
    _In_    uuid_t                principal,
    _In_    enum OSIOCtlRequest   request,
    _In_    void*                 buffer,
    _In_    size_t                length);

/**
 * @brief Queues the job that releases the devices whose controllers are all there
 * now (connections.c). Called after a controller was enabled, by this bus or by the
 * PCI bus for the ACPI node of a function, and by bus.c once binding is enabled. The
 * job does nothing before that. Takes no lock. A job that can't be queued is logged,
 * and the devices then wait until the next call.
 *
 * @param path The path of the controller, for the log.
 */
__EXTERN void
AcpiConnectionsReleaseWaiting(
    _In_ const char* path);

/**
 * @brief Finds the route of an interrupt line past the _CRS lines. Called
 * with the device lock held.
 *
 * @param device The device.
 * @param index  A line index of at least Resources.InterruptCount.
 * @return The route when the line exists and its pin is routed, or NULL.
 */
__EXTERN struct AcpiBusRoute*
AcpiConnectionsRoutedLine(
    _In_ struct AcpiBusDevice* device,
    _In_ uint32_t              index);

/**
 * @brief Has the GPIO controller's driver set up the hardware of a routed
 * line before the line is attached for the device's driver, or undo it
 * after the line was released. Takes the dependency lock. A failure is
 * logged.
 */
__EXTERN oserr_t
AcpiConnectionsConnectLine(
    _In_    struct AcpiBusDevice* device,
    _InOut_ struct AcpiBusRoute*  route);

__EXTERN oserr_t
AcpiConnectionsDisconnectLine(
    _In_    struct AcpiBusDevice* device,
    _InOut_ struct AcpiBusRoute*  route);

#endif //!__DEVICED_BUS_ACPI_DEVICE_H__
