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
 * TLMM device list: setup and teardown of a TLMM, its serving state and the
 * GPIO controller it enables in deviced. The route rule and the PDC writes
 * are in route.c.
 *
 * Setup of a TLMM, in this order:
 * 1. DevicePrepare. The bus switches nothing for an ACPI device, but a
 *    controller's device must be prepared.
 * 2. DeviceConnectionsQuery for the number of interrupt resources of the
 *    device, which the route rule needs.
 * 3. The start line, which names the PDC and its address before the first
 *    read, so a PDC that is not clocked and hangs the read leaves its name
 *    on the screen. Then the PDC window is taken from the device's resources
 *    and mapped, and its version is read once. No ACPI table names the PDC.
 *    The manifest declares it ("register-windows"), and deviced registers it
 *    and hands it over after the ranges of _CRS. The driver finds it by its
 *    address and never registers device I/O itself. A PDC that can't be
 *    used leaves every pin without a line, and the TLMM still serves, so the
 *    devices that wait for it are released and their drivers log why they
 *    get no interrupt.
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
 * whose line is another GSIV is refused. Only deviced can reach the gpio
 * contract of this driver: it learns the endpoint from deviced, and the
 * other GPIO drivers of the tree do not check their caller either.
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
 * Teardown runs the other way, and each step is done once:
 * 0. A TLMM with a connected pin refuses to go with OS_EBUSY.
 * 1. DeviceControllerDisable. OS_EBUSY means deviced still has a pin
 *    connected. The TLMM then keeps serving. OS_ENOENT means deviced ended
 *    the controller already.
 * 2. The TLMM stops serving.
 * 3. DeviceIoRelease of the PDC window, then DeviceStop, after which deviced
 *    removes the window again.
 *
 * Locking: g_lock serializes registration, unregistration and unload,
 * which call deviced. g_serviceLock protects the list and the serving
 * state, and a request from deviced holds it while it runs. It is never
 * held across a call to deviced. Order: g_lock, then g_serviceLock.
 */

#include <ddk/devices/acpi.h>
#include <ddk/devices/connections.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <os/usched/mutex.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <ctt_gpio_service_server.h>

#include "device.h"
#include "route.h"

extern gracht_server_t* __crt_get_module_server(void);

_Static_assert(TLMM_MAX_RESOURCES <= DEVICE_CONNECTIONS_MAX_LINES,
               "the bus must hand over the GSIV of every resource the driver uses");

// The most TLMMs the driver serves. A Snapdragon has one.
#define __MAX_DEVICES 4

/**
 * @brief What setup has done for a TLMM, and what teardown must undo. Each
 * stage includes the ones before it.
 */
enum __TlmmStage {
    // The slot is free.
    __TlmmStageNone = 0,
    // Listed, nothing to undo.
    __TlmmStageListed,
    // DevicePrepare succeeded.
    __TlmmStagePrepared,
    // The PDC window is mapped.
    __TlmmStagePdcMapped
};

/**
 * @brief Whether requests from deviced reach a TLMM.
 */
enum __TlmmServeState {
    __TlmmServeOff = 0,
    __TlmmServeOn
};

/**
 * @brief Whether deviced uses the TLMM as a GPIO controller.
 */
enum __TlmmControllerState {
    __TlmmControllerOff = 0,
    __TlmmControllerOn
};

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
 * @brief One TLMM. ResourceCount is the number of interrupt resources of
 * its ACPI device, at most TLMM_MAX_RESOURCES, and Gsivs their lines as the
 * bus answered them. Pins, PdcPins and PinLog have one entry per resource:
 * whether deviced connected the pin that resource carries, its PDC pin, and
 * whether a refusal was logged.
 */
struct __TlmmDevice {
    uuid_t                     DeviceId;
    char                       Path[ACPI_DEVICE_MAX_PATH];
    uint32_t                   ResourceCount;
    uint32_t                   Gsivs[TLMM_MAX_RESOURCES];
    TLMMPdc_t                  Pdc;
    enum __TlmmStage           Stage;
    enum __TlmmServeState      Serve;
    enum __TlmmControllerState Controller;
    enum __TlmmPinState        Pins[TLMM_MAX_RESOURCES];
    uint32_t                   PdcPins[TLMM_MAX_RESOURCES];
    enum __TlmmPinLog          PinLog[TLMM_MAX_RESOURCES];
};

static struct __TlmmDevice g_devices[__MAX_DEVICES];
static struct usched_mtx   g_lock;
static struct usched_mtx   g_serviceLock;
static bool                g_protocolRegistered;

/////////////////////////////////////////////////////////////////////////////
// The list. g_lock or g_serviceLock must be held.

static struct __TlmmDevice*
__FindDevice(
    _In_ uuid_t deviceId)
{
    for (int i = 0; i < __MAX_DEVICES; i++) {
        if (g_devices[i].Stage != __TlmmStageNone && g_devices[i].DeviceId == deviceId) {
            return &g_devices[i];
        }
    }
    return NULL;
}

static void
__SetServe(
    _In_ struct __TlmmDevice*  device,
    _In_ enum __TlmmServeState serve)
{
    usched_mtx_lock(&g_serviceLock);
    device->Serve = serve;
    usched_mtx_unlock(&g_serviceLock);
}

// Takes g_serviceLock and finds a TLMM that serves. The lock is held on
// return also when NULL is returned.
static struct __TlmmDevice*
__LockServing(
    _In_ uuid_t deviceId)
{
    struct __TlmmDevice* device;

    usched_mtx_lock(&g_serviceLock);
    device = __FindDevice(deviceId);
    if (device == NULL || device->Serve != __TlmmServeOn) {
        return NULL;
    }
    return device;
}

/////////////////////////////////////////////////////////////////////////////
// Setup and teardown. g_lock must be held.

// Reads the interrupt resources of the device from the bus: their number
// and the GSIV of each. Nothing is read from the hardware. Resources past
// TLMM_MAX_RESOURCES are not used.
static oserr_t
__ReadResources(
    _In_ struct __TlmmDevice* device)
{
    struct DeviceConnectionsRequest answer;
    oserr_t                         oserr;

    oserr = DeviceConnectionsQuery(device->DeviceId, DEVICE_CONNECTIONS_DEVICE, &answer);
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
    _In_ struct __TlmmDevice* device)
{
    struct DeviceResources resources;
    oserr_t                oserr;

    oserr = DeviceGetResources(device->DeviceId, &resources);
    if (oserr != OS_EOK) {
        ERROR("qcom-tlmm: %s: reading the device resources failed: %u, no pin gets a line", device->Path, oserr);
        return oserr;
    }

    for (uint32_t i = 0; i < resources.Count; i++) {
        const DeviceIo_t* io = &resources.Registers[i];

        if (io->Type == DeviceIoMemoryBased && io->Access.Memory.PhysicalBase == TLMM_PDC_BASE &&
            io->Access.Memory.Length >= TLMM_PDC_LENGTH) {
            device->Pdc.Registers = *io;
            return OS_EOK;
        }
    }
    ERROR("qcom-tlmm: %s: the device has no PDC window at 0x%x, check register-windows of qcom-tlmm.yaml, "
          "no pin gets a line", device->Path, TLMM_PDC_BASE);
    return OS_ENOENT;
}

// Step 3 of the setup. A PDC that can't be found, mapped or has an unknown
// version is logged and leaves the layout unknown or refused, and setup goes
// on, see the top of this file.
static void
__OpenPdc(
    _In_ struct __TlmmDevice* device)
{
    oserr_t oserr;

    DEBUG("qcom-tlmm: %s: %u interrupt resources, %u routable, PDC registers at 0x%x, reading them now",
          device->Path, device->ResourceCount, __RoutableCount(device), TLMM_PDC_BASE);

    oserr = __FindPdcWindow(device);
    if (oserr != OS_EOK) {
        return;
    }

    oserr = DeviceIoAcquire(&device->Pdc.Registers);
    if (oserr != OS_EOK) {
        ERROR("qcom-tlmm: %s: mapping the PDC window failed: %u, no pin gets a line", device->Path, oserr);
        return;
    }
    device->Stage = __TlmmStagePdcMapped;

    // TLMMPdcIdentify logs a version it does not know.
    (void)TLMMPdcIdentify(&device->Pdc, device->Path);
}

static oserr_t
__RegisterProtocol(void)
{
    int result;

    if (g_protocolRegistered) {
        return OS_EOK;
    }

    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_gpio_server_protocol);
    if (result) {
        ERROR("qcom-tlmm: registering the GPIO controller protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    g_protocolRegistered = true;
    return OS_EOK;
}

static oserr_t
__StartDevice(
    _In_ struct __TlmmDevice* device)
{
    oserr_t oserr;

    oserr = DeviceSetStage(device->DeviceId, DevicePrepare);
    if (oserr != OS_EOK) {
        ERROR("qcom-tlmm: %s: preparing the device failed: %u", device->Path, oserr);
        return oserr;
    }
    device->Stage = __TlmmStagePrepared;

    oserr = __ReadResources(device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    __OpenPdc(device);

    oserr = __RegisterProtocol();
    if (oserr != OS_EOK) {
        return oserr;
    }

    __SetServe(device, __TlmmServeOn);
    oserr = DeviceControllerEnable(device->DeviceId, DEVICE_CONTROLLER_GPIO);
    if (oserr != OS_EOK) {
        ERROR("qcom-tlmm: %s: enabling the GPIO controller failed: %u", device->Path, oserr);
        return oserr;
    }
    device->Controller = __TlmmControllerOn;
    return OS_EOK;
}

static oserr_t
__StopDevice(
    _In_ struct __TlmmDevice* device)
{
    oserr_t oserr;

    // A connected pin still drives the line of a driver. deviced disconnects
    // it when that driver releases the line, and only then may the TLMM go.
    if (__ConnectedCount(device) != 0) {
        return OS_EBUSY;
    }

    if (device->Controller == __TlmmControllerOn) {
        oserr = DeviceControllerDisable(device->DeviceId, DEVICE_CONTROLLER_GPIO);
        if (oserr != OS_EOK && oserr != OS_ENOENT) {
            return oserr;
        }
        device->Controller = __TlmmControllerOff;
    }

    __SetServe(device, __TlmmServeOff);

    if (device->Stage >= __TlmmStagePdcMapped) {
        oserr = DeviceIoRelease(&device->Pdc.Registers);
        if (oserr != OS_EOK) {
            ERROR("qcom-tlmm: %s: releasing the PDC window failed: %u", device->Path, oserr);
            return oserr;
        }
        device->Pdc.Layout = TLMMPdcLayoutUnknown;
        device->Stage = __TlmmStagePrepared;
    }

    if (device->Stage >= __TlmmStagePrepared) {
        oserr = DeviceSetStage(device->DeviceId, DeviceStop);
        if (oserr != OS_EOK) {
            ERROR("qcom-tlmm: %s: stopping the device failed: %u", device->Path, oserr);
            return oserr;
        }
        device->Stage = __TlmmStageListed;
    }
    return OS_EOK;
}

// Tears a TLMM down and frees its slot, or keeps it when a step fails.
static oserr_t
__ReleaseDevice(
    _In_ struct __TlmmDevice* device)
{
    oserr_t oserr;

    // One line per attempt, for every step that can fail. A step that logs
    // its own error (the PDC window, DeviceStop) adds this one line.
    oserr = __StopDevice(device);
    if (oserr != OS_EOK) {
        WARNING("qcom-tlmm: %s: teardown did not finish (%u, %u pins connected), the TLMM keeps serving",
                device->Path, oserr, __ConnectedCount(device));
        return oserr;
    }

    usched_mtx_lock(&g_serviceLock);
    memset(device, 0, sizeof(*device));
    usched_mtx_unlock(&g_serviceLock);
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Entry points for main.c.

void
TlmmDeviceInitialize(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_serviceLock, USCHED_MUTEX_PLAIN);
}

void
TlmmDeviceRegister(
    _In_ uuid_t      deviceId,
    _In_ const char* path)
{
    struct __TlmmDevice* device = NULL;
    oserr_t              oserr;

    usched_mtx_lock(&g_lock);
    if (__FindDevice(deviceId) != NULL) {
        WARNING("qcom-tlmm: %s: device %u is already registered", path, deviceId);
        usched_mtx_unlock(&g_lock);
        return;
    }

    usched_mtx_lock(&g_serviceLock);
    for (int i = 0; i < __MAX_DEVICES; i++) {
        if (g_devices[i].Stage == __TlmmStageNone) {
            device = &g_devices[i];
            memset(device, 0, sizeof(*device));
            device->DeviceId = deviceId;
            snprintf(device->Path, sizeof(device->Path), "%s", path);
            device->Stage = __TlmmStageListed;
            break;
        }
    }
    usched_mtx_unlock(&g_serviceLock);
    if (device == NULL) {
        ERROR("qcom-tlmm: %s: the driver serves at most %u TLMMs", path, __MAX_DEVICES);
        usched_mtx_unlock(&g_lock);
        return;
    }

    oserr = __StartDevice(device);
    if (oserr != OS_EOK) {
        (void)__ReleaseDevice(device);
    }
    usched_mtx_unlock(&g_lock);
}

oserr_t
TlmmDeviceUnregister(
    _In_ uuid_t deviceId)
{
    struct __TlmmDevice* device;
    oserr_t              oserr;

    usched_mtx_lock(&g_lock);
    device = __FindDevice(deviceId);
    if (device == NULL) {
        usched_mtx_unlock(&g_lock);
        return OS_ENOENT;
    }
    oserr = __ReleaseDevice(device);
    usched_mtx_unlock(&g_lock);
    return oserr;
}

void
TlmmDeviceReleaseAll(void)
{
    usched_mtx_lock(&g_lock);
    for (int i = 0; i < __MAX_DEVICES; i++) {
        if (g_devices[i].Stage != __TlmmStageNone) {
            (void)__ReleaseDevice(&g_devices[i]);
        }
    }
    usched_mtx_unlock(&g_lock);
}

/////////////////////////////////////////////////////////////////////////////
// The requests of deviced. Each holds g_serviceLock while it runs.

oserr_t
TlmmDeviceRoute(
    _In_  uuid_t    deviceId,
    _In_  uint32_t  pin,
    _Out_ uint32_t* resourceIndex)
{
    struct __TlmmDevice* device;
    uint32_t             pdcPin;
    oserr_t              oserr = OS_ENOENT;

    // A pin only has a route when the connect for it can work later: a
    // usable PDC and a PDC pin for the line of its resource.
    device = __LockServing(deviceId);
    if (device != NULL) {
        oserr = __PinRoute(device, pin, resourceIndex, &pdcPin);
    }
    usched_mtx_unlock(&g_serviceLock);
    return oserr;
}

oserr_t
TlmmDeviceConnect(
    _In_ uuid_t   deviceId,
    _In_ uint32_t pin,
    _In_ uint32_t flags,
    _In_ uint32_t line)
{
    struct __TlmmDevice* device;
    uint32_t             resource;
    uint32_t             pdcPin;
    oserr_t              oserr = OS_ENOENT;

    device = __LockServing(deviceId);
    if (device == NULL) {
        usched_mtx_unlock(&g_serviceLock);
        return oserr;
    }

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
        oserr = TLMMPdcConnect(&device->Pdc, pdcPin, flags);
        if (oserr == OS_EOK) {
            device->Pins[resource] = __TlmmPinConnected;
            device->PdcPins[resource] = pdcPin;
            NOTICE("qcom-tlmm: %s: pin 0x%x drives GSIV %u through PDC pin %u, flags 0x%x", device->Path, pin,
                   line, pdcPin, flags);
        }
    }
    usched_mtx_unlock(&g_serviceLock);
    return oserr;
}

oserr_t
TlmmDeviceDisconnect(
    _In_ uuid_t   deviceId,
    _In_ uint32_t pin)
{
    struct __TlmmDevice* device;
    uint32_t             resource;
    oserr_t              oserr = OS_ENOENT;

    device = __LockServing(deviceId);
    if (device == NULL) {
        usched_mtx_unlock(&g_serviceLock);
        return oserr;
    }

    if (TLMMRouteResource(pin, device->ResourceCount, &resource) != OS_EOK ||
        device->Pins[resource] != __TlmmPinConnected) {
        oserr = OS_ENOENT;
    } else {
        oserr = TLMMPdcDisconnect(&device->Pdc, device->PdcPins[resource]);
        if (oserr == OS_EOK) {
            device->Pins[resource] = __TlmmPinIdle;
        }
    }
    usched_mtx_unlock(&g_serviceLock);
    return oserr;
}
