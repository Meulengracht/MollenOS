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
 * Qualcomm TLMM driver (QCOM0F0C), stage N4 of docs/acpi-input-design.md:
 * the block type of a TLMM, its setup hooks and its three interrupt requests
 * for the shared platform controller host
 * (modules/platform/common/controller-host.c), and the module itself
 * (PLATFORM_CONTROLLER_MODULE). The driver only tells deviced which GIC line
 * carries a GpioInt pin, and sets up the PDC pin of that line while a driver
 * uses it. It serves no GPIO line: the GPIO table has no line functions, so
 * set_direction, set_value and get_value answer OS_ENOTSUPPORTED, as reading
 * or changing a line would touch a TLMM register. The route rule and the PDC
 * writes are in route.c.
 *
 * The host runs the setup of a TLMM in this order:
 * 1. The namespace path is kept for the log, then DevicePrepare. The bus
 *    switches nothing for an ACPI device, but a controller's device must be
 *    prepared.
 * 2. DeviceConnectionsQuery for the number of interrupt resources of the
 *    device, which the route rule needs.
 * 3. The start line, which names the PDC and its address before the first
 *    read, so a PDC that is not clocked and hangs the read leaves its name
 *    on the screen. Then the PDC window is taken from the device's resources
 *    and mapped, and its version is read once. No ACPI table names the PDC.
 *    The manifest declares it ("register-windows"), and deviced registers it
 *    and hands it over after the ranges of _CRS. The driver finds it by its
 *    address and never registers device I/O itself. A PDC that can't be
 *    found or mapped (PlatformControllerRangesOptional) or has an unknown
 *    version leaves every pin without a line, and the TLMM still serves, so
 *    the devices that wait for it are released and their drivers log why
 *    they get no interrupt.
 * 4. The gpio contract is registered with the module's IPC server (once).
 * 5. The TLMM starts serving.
 * 6. DeviceControllerEnable for GPIO. deviced asks for routes from a job
 *    after this, so step 5 comes first.
 * No TLMM register is read or written, and only the IRQ_CFG of a pin that
 * deviced connects is written in the PDC.
 *
 * Who decides about a pin: deviced asks for a route, and connects the pin
 * when a driver reserves its line. The PDC pin is the one of the line of
 * the pin's resource, as the bus gave the resources at start. A connect
 * whose line is another GSIV is refused. Only deviced is meant to call the
 * gpio contract of this driver, but nothing here enforces that: the host's
 * GPIO adapter does not check who sends a request, for any GPIO driver.
 *
 * A driver that starts again (after a crash) begins with every pin idle.
 * PDC enables that an earlier run set stay set, as the PDC also serves pins
 * that are not this driver's, so nothing clears them at start. deviced only
 * accepts the new run as GPIO controller once the old one has ended (a
 * request to it failed) and its connected pins were disconnected, which
 * happens when their drivers release the lines. So when the new run starts
 * to serve, deviced holds no connected route, and the next reservation
 * connects the pin again, which writes its type and enable once more. See
 * docs/acpi-input-design.md, "As built in N4".
 *
 * Teardown runs when the module stops, and after a failed setup:
 * 0. A TLMM with a connected pin refuses to go with OS_EBUSY (CanStop).
 * 1. DeviceControllerDisable. OS_EBUSY means deviced still has a pin
 *    connected. The TLMM then keeps serving. OS_ENOENT means deviced ended
 *    the controller already.
 * 2. The TLMM stops serving, and the PDC layout is forgotten.
 * 3. DeviceIoRelease of the PDC window, then DeviceStop, after which deviced
 *    removes the window again.
 *
 * Locking: the host's Lock serializes registration and the module stop,
 * which call deviced. The host's ListLock protects the list. The ServeLock
 * of a TLMM protects its serving state, and a request from deviced holds it
 * while it runs (the host's GPIO adapter takes it). Neither is held across a
 * call to deviced, and the requests never call deviced. Order: Lock, then
 * ListLock or ServeLock, which are never held together.
 */

#include <ddk/platform/controller-module.h>
#include <ddk/devices/acpi.h>
#include <ddk/devices/connections.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <os/usched/mutex.h>
#include <stdio.h>
#include <string.h>

#include <ctt_gpio_service_server.h>

#include "route.h"

_Static_assert(TLMM_MAX_RESOURCES <= DEVICE_CONNECTIONS_MAX_LINES,
               "the bus must hand over the GSIV of every resource the driver uses");

// route.c reads the pin flags with its own names for these bits.
_Static_assert(CTT_GPIO_INTERRUPT_FLAGS_LEVEL == 0x1, "the level flag must match route.c");
_Static_assert(CTT_GPIO_INTERRUPT_FLAGS_ACTIVE_LOW == 0x2, "the active low flag must match route.c");
_Static_assert(CTT_GPIO_INTERRUPT_FLAGS_ACTIVE_BOTH == 0x4, "the active both flag must match route.c");

// The driver serves one kind of device, the TLMM.
#define __TLMM_KIND 0U

/**
 * @brief Whether g_pdcLock is set up. The first Describe sets it up, under
 * the host's Lock and before any TLMM serves.
 */
enum __TlmmPdcLockState {
    __TlmmPdcLockNone = 0,
    __TlmmPdcLockReady
};

// The PDC is one block of the SoC, at TLMM_PDC_BASE for every TLMM. The
// host serializes the requests of one TLMM only, so this lock keeps the
// read-modify-write of an IRQ_CFG register whole when two TLMMs connect or
// disconnect at the same time. Order: the device's ServeLock, then this.
static struct usched_mtx       g_pdcLock;
static enum __TlmmPdcLockState g_pdcLockState;

/**
 * @brief Whether the PDC pin of an interrupt resource is enabled by this
 * driver. A driver that starts again begins with every pin idle, also when
 * an earlier run left a PDC enable set (see the top of this file).
 */
enum __TlmmPinState {
    __TlmmPinIdle = 0,
    __TlmmPinConnected
};

/**
 * @brief Whether a refused connect of a resource was logged, so a driver
 * that retries its reservation does not fill the screen.
 */
enum __TlmmPinLog {
    __TlmmPinLogQuiet = 0,
    __TlmmPinLogRefusalShown
};

/**
 * @brief One TLMM, kept as the State of its host record. ResourceCount is
 * the number of interrupt resources of its ACPI device, at most
 * TLMM_MAX_RESOURCES, and Gsivs their lines as the bus answered them. Pins,
 * PdcPins and PinLog have one entry per resource: whether deviced connected
 * the pin that resource carries, its PDC pin, and whether a refusal was
 * logged.
 */
struct __TlmmDevice {
    char                Path[ACPI_DEVICE_MAX_PATH];
    uint32_t            ResourceCount;
    uint32_t            Gsivs[TLMM_MAX_RESOURCES];
    TLMMPdc_t           Pdc;
    enum __TlmmPinState Pins[TLMM_MAX_RESOURCES];
    uint32_t            PdcPins[TLMM_MAX_RESOURCES];
    enum __TlmmPinLog   PinLog[TLMM_MAX_RESOURCES];
};

// Reads the interrupt resources of the device from the bus: their number
// and the GSIV of each. Nothing is read from the hardware. Resources past
// TLMM_MAX_RESOURCES are not used.
static oserr_t
__ReadResources(
    _In_ uuid_t               deviceId,
    _In_ struct __TlmmDevice* device)
{
    struct DeviceConnectionsRequest answer;
    oserr_t                         oserr;

    oserr = DeviceConnectionsQuery(deviceId, DEVICE_CONNECTIONS_DEVICE, &answer);
    if (oserr != OS_EOK) {
        ERROR("qcom-tlmm: %s: reading the interrupt resources failed: %u", device->Path, oserr);
        return oserr;
    }
    device->ResourceCount = answer.InterruptCount < TLMM_MAX_RESOURCES ? answer.InterruptCount : TLMM_MAX_RESOURCES;
    memcpy(device->Gsivs, answer.Gsivs, device->ResourceCount * sizeof(uint32_t));
    return OS_EOK;
}

// The number of resources that carry a pin of their own.
static uint32_t
__RoutableCount(
    _In_ const struct __TlmmDevice* device)
{
    return device->ResourceCount > TLMM_SUMMARY_RESOURCES ? device->ResourceCount - TLMM_SUMMARY_RESOURCES : 0;
}

// The number of pins this run of the driver has connected.
static uint32_t
__ConnectedCount(
    _In_ const struct __TlmmDevice* device)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < device->ResourceCount; i++) {
        if (device->Pins[i] == __TlmmPinConnected) {
            count++;
        }
    }
    return count;
}

// Finds the resource that carries a pin and the PDC pin of its line. The
// line is the GSIV of the resource as the bus gave it at start, never one a
// caller names. A resource whose line no PDC pin drives has no route.
static oserr_t
__PinRoute(
    _In_  const struct __TlmmDevice* device,
    _In_  uint32_t                   pin,
    _Out_ uint32_t*                  resource,
    _Out_ uint32_t*                  pdcPin)
{
    oserr_t oserr;

    // Without a usable PDC no pin can get a line (I9).
    if (device->Pdc.Layout != TLMMPdcLayoutConfigEnable) {
        return OS_ENOTSUPPORTED;
    }

    oserr = TLMMRouteResource(pin, device->ResourceCount, resource);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return TLMMPdcPinOfLine(device->Gsivs[*resource], pdcPin);
}

// Finds the PDC window among the resources of the device: the memory range
// at TLMM_PDC_BASE of at least TLMM_PDC_LENGTH bytes, which deviced adds from
// the manifest after the ranges of _CRS.
static oserr_t
__FindPdcWindow(
    _In_  uuid_t                     deviceId,
    _In_  const struct __TlmmDevice* device,
    _Out_ DeviceIo_t*                windowOut)
{
    struct DeviceResources resources;
    oserr_t                oserr;

    oserr = DeviceGetResources(deviceId, &resources);
    if (oserr != OS_EOK) {
        ERROR("qcom-tlmm: %s: reading the device resources failed: %u, no pin gets a line", device->Path, oserr);
        return oserr;
    }

    for (uint32_t i = 0; i < resources.Count; i++) {
        const DeviceIo_t* io = &resources.Registers[i];

        if (io->Type == DeviceIoMemoryBased && io->Access.Memory.PhysicalBase == TLMM_PDC_BASE &&
            io->Access.Memory.Length >= TLMM_PDC_LENGTH) {
            *windowOut = *io;
            return OS_EOK;
        }
    }
    ERROR("qcom-tlmm: %s: the device has no PDC window at 0x%x, check register-windows of qcom-tlmm.yaml, "
          "no pin gets a line", device->Path, TLMM_PDC_BASE);
    return OS_ENOENT;
}

/////////////////////////////////////////////////////////////////////////////
// Host hooks. The host holds its Lock for each of them.

// Step 1 of the setup: the path the driver contract handler passed as the
// context, for the log. The first TLMM also sets up the PDC lock.
static oserr_t
__TlmmDescribe(
    _In_ PlatformControllerDevice_t* record,
    _In_ const void*                 context)
{
    struct __TlmmDevice* device = record->State;

    if (g_pdcLockState == __TlmmPdcLockNone) {
        usched_mtx_init(&g_pdcLock, USCHED_MUTEX_PLAIN);
        g_pdcLockState = __TlmmPdcLockReady;
    }
    snprintf(device->Path, sizeof(device->Path), "%s", (const char*)context);
    return OS_EOK;
}

// Steps 2 and 3 of the setup, up to the mapping. A PDC window that can't be
// found is logged and leaves the TLMM without ranges, and setup goes on.
static oserr_t
__TlmmSelectRanges(
    _In_ PlatformControllerDevice_t* record)
{
    struct __TlmmDevice* device = record->State;
    oserr_t              oserr;

    oserr = __ReadResources(record->DeviceId, device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    DEBUG("qcom-tlmm: %s: %u interrupt resources, %u routable, PDC registers at 0x%x, reading them now",
          device->Path, device->ResourceCount, __RoutableCount(device), TLMM_PDC_BASE);

    oserr = __FindPdcWindow(record->DeviceId, device, &record->Ranges[0]);
    if (oserr != OS_EOK) {
        return OS_EOK;
    }
    record->RangeCount = 1;
    return OS_EOK;
}

// The rest of step 3: the version of a mapped PDC is read once. A PDC that
// is not mapped or has an unknown version leaves the layout unknown or
// refused, and setup goes on.
static oserr_t
__TlmmCheck(
    _In_ PlatformControllerDevice_t* record)
{
    struct __TlmmDevice* device = record->State;

    if (record->RangesAcquired == 0) {
        return OS_EOK;
    }

    // The PDC writes use this copy of the mapped window. The host releases
    // its own in teardown, after Restore has forgotten the layout.
    device->Pdc.Registers = record->Ranges[0];

    // TLMMPdcIdentify logs a version it does not know.
    (void)TLMMPdcIdentify(&device->Pdc, device->Path);
    return OS_EOK;
}

// Step 0 of the teardown. The host holds the ServeLock of the TLMM, so no
// request changes the pins while this counts them.
static oserr_t
__TlmmCanStop(
    _In_ PlatformControllerDevice_t* record)
{
    struct __TlmmDevice* device = record->State;

    // A connected pin still drives the line of a driver. deviced disconnects
    // it when that driver releases the line, and only then may the TLMM go.
    if (__ConnectedCount(device) != 0) {
        return OS_EBUSY;
    }
    return OS_EOK;
}

// The TLMM no longer serves. Without a layout nothing writes the PDC, which
// the host unmaps next.
static oserr_t
__TlmmRestore(
    _In_ PlatformControllerDevice_t* record)
{
    struct __TlmmDevice* device = record->State;

    device->Pdc.Layout = TLMMPdcLayoutUnknown;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The interrupt requests of gpio.gr. The host's GPIO adapter runs each with
// the ServeLock of the TLMM held, once the TLMM serves.

// interrupt_route: the interrupt resource that carries a pin. The flags do
// not matter for the route. OS_ENOTSUPPORTED for a pin without a line of its
// own, or when the PDC can't be used.
static oserr_t
__TlmmRoute(
    _In_  void*     state,
    _In_  uint32_t  pin,
    _In_  uint32_t  flags,
    _Out_ uint32_t* resourceIndex)
{
    struct __TlmmDevice* device = state;
    uint32_t             pdcPin;

    (void)flags;

    // A pin only has a route when the connect for it can work later: a
    // usable PDC and a PDC pin for the line of its resource.
    return __PinRoute(device, pin, resourceIndex, &pdcPin);
}

// interrupt_connect: programs the PDC pin that drives line for the pin's
// trigger and enables it. OS_EEXISTS for a pin that is connected already,
// OS_ENOTSUPPORTED for a pin or line without a PDC pin, OS_EINVALPARAMS for
// a line that is not the one of the pin's resource, or the error of the
// write.
static oserr_t
__TlmmConnect(
    _In_ void*    state,
    _In_ uint32_t pin,
    _In_ uint32_t flags,
    _In_ uint32_t line)
{
    struct __TlmmDevice* device = state;
    uint32_t             resource;
    uint32_t             pdcPin;
    oserr_t              oserr;

    // The PDC pin comes from pin alone. line must be the GSIV of the pin's
    // resource, so a caller can't type and enable a PDC pin that belongs to
    // another line. A refusal is logged once per resource.
    oserr = __PinRoute(device, pin, &resource, &pdcPin);
    if (oserr == OS_EOK && line != device->Gsivs[resource]) {
        oserr = OS_EINVALPARAMS;
    }
    if (oserr != OS_EOK) {
        if (oserr == OS_EINVALPARAMS && device->PinLog[resource] == __TlmmPinLogQuiet) {
            ERROR("qcom-tlmm: %s: pin 0x%x is GSIV %u, a connect for GSIV %u is refused", device->Path, pin,
                  device->Gsivs[resource], line);
            device->PinLog[resource] = __TlmmPinLogRefusalShown;
        }
    } else if (device->Pins[resource] == __TlmmPinConnected) {
        oserr = OS_EEXISTS;
    } else {
        usched_mtx_lock(&g_pdcLock);
        oserr = TLMMPdcConnect(&device->Pdc, pdcPin, flags);
        usched_mtx_unlock(&g_pdcLock);
        if (oserr == OS_EOK) {
            device->Pins[resource] = __TlmmPinConnected;
            device->PdcPins[resource] = pdcPin;
            NOTICE("qcom-tlmm: %s: pin 0x%x drives GSIV %u through PDC pin %u, flags 0x%x", device->Path, pin,
                   line, pdcPin, flags);
        }
    }
    return oserr;
}

// interrupt_disconnect: clears the enable of a connected pin. OS_ENOENT for
// a pin that is not connected, or the error of the write.
static oserr_t
__TlmmDisconnect(
    _In_ void*    state,
    _In_ uint32_t pin)
{
    struct __TlmmDevice* device = state;
    uint32_t             resource;
    oserr_t              oserr;

    if (TLMMRouteResource(pin, device->ResourceCount, &resource) != OS_EOK ||
        device->Pins[resource] != __TlmmPinConnected) {
        oserr = OS_ENOENT;
    } else {
        usched_mtx_lock(&g_pdcLock);
        oserr = TLMMPdcDisconnect(&device->Pdc, device->PdcPins[resource]);
        usched_mtx_unlock(&g_pdcLock);
        if (oserr == OS_EOK) {
            device->Pins[resource] = __TlmmPinIdle;
        }
    }
    return oserr;
}

// No line function: the driver touches no TLMM register, so it reads and
// changes no line.
static const PlatformGpioOperations_t g_gpioOperations = {
    PLATFORM_GPIO_PROTOCOL,
    .InterruptRoute = __TlmmRoute,
    .InterruptConnect = __TlmmConnect,
    .InterruptDisconnect = __TlmmDisconnect
};

static const PlatformControllerBlockType_t g_blockTypes[] = {
    {
        .Kind = __TLMM_KIND,
        .AcpiId = "QCOM0F0C",
        .StateSize = sizeof(struct __TlmmDevice),
        .RangeMode = PlatformControllerRangesOptional,
        .Operations = {
            .Describe = __TlmmDescribe,
            .SelectRanges = __TlmmSelectRanges,
            .Check = __TlmmCheck,
            .CanStop = __TlmmCanStop,
            .Restore = __TlmmRestore
        },
        .Gpio = &g_gpioOperations
    }
};

static const PlatformControllerModule_t g_module = {
    .LogTag = "qcom-tlmm",
    .Types = g_blockTypes,
    .TypeCount = sizeof(g_blockTypes) / sizeof(g_blockTypes[0]),
    .Description = PlatformControllerDescriptionAcpi
};

PLATFORM_CONTROLLER_MODULE(g_module)
