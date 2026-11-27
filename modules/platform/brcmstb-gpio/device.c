/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Broadcom STB GPIO device list: setup and teardown of GPIO blocks, their
 * serving state and the GPIO controller they enable in deviced. The GPIO
 * requests from deviced are handled in main.c.
 *
 * Setup of a block, in this order:
 * 1. DeviceFirmwareNodeRead, and the bank layout from
 *    "brcm,gpio-bank-widths" (GioDescribe). This reads firmware data only.
 * 2. DevicePrepare. The block has no dependencies in the bundled trees.
 * 3. DeviceGetResources. The first window must be memory and cover every
 *    bank. DeviceIoAcquire maps it.
 * 4. The gpio contract is registered with the module's IPC server (once per
 *    module).
 * 5. The block starts serving: requests for it reach main.c.
 * 6. DeviceControllerEnable for GPIO. deviced finds the block's own node to
 *    be the GPIO controller, since it has "gpio-controller". deviced may send
 *    requests before this returns, which is why step 5 comes first.
 * There is no DeviceStart. That stage lets a device do DMA, and a GPIO block
 * does none. DevicePrepare already gives access to the registers, and
 * DeviceControllerEnable only needs a prepared device. On the BCM2712 every
 * peripheral has a DMA route, so deviced refuses DeviceStart with
 * OS_ECANCELLED for a driver that never opened a DMA context. The first
 * Compute Module 5 run failed that way.
 * No line is read or changed during setup. Lines keep what the boot
 * firmware set until deviced asks for a change.
 *
 * Teardown runs the other way, and each step is done once:
 * 1. DeviceControllerDisable. OS_EBUSY means a device still uses a line,
 *    for example a regulator of the SD host. The block then keeps serving and
 *    stays on the list. OS_ENOENT means deviced already ended the controller,
 *    so nothing is left to disable.
 * 2. The block stops serving. A running request finishes first.
 * 3. DeviceIoRelease and DeviceStop.
 * A failed step leaves the block on the list with the steps before it done.
 * The next GioDeviceUnregister, or the module unload, starts at the step that
 * failed. Unlike the Raspberry Pi firmware driver there is no cleanup job:
 * deviced asks again when it removes the device.
 *
 * Locking:
 * - g_lock serializes registration, unregistration and unload. These call
 *   deviced and may hold the lock for a long time.
 * - g_serviceLock protects g_devices and the serving state of each block.
 *   A GPIO request holds it while it runs (GioDeviceLockServing and
 *   GioDeviceUnlock, called from main.c), so stopping to serve waits for a
 *   running request, and two requests never change a register at the same
 *   time. It is never held across a call to deviced, because deviced may send
 *   a request while it handles our call, and that request needs this lock.
 *   Order: g_lock, then g_serviceLock.
 */

#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <ds/list.h>
#include <os/usched/mutex.h>
#include <stdlib.h>

#include <ctt_gpio_service_server.h>

#include "device.h"

extern gracht_server_t* __crt_get_module_server(void);

/**
 * @brief What setup has done for a block, and what teardown must undo.
 * Each stage includes the ones before it.
 */
enum __GioSetupStage {
    // Nothing to undo.
    __GioStageNone,
    // DevicePrepare succeeded and DeviceStop has not.
    __GioStagePrepared,
    // The register window is acquired and mapped.
    __GioStageRegisters
};

/**
 * @brief Whether GPIO requests for a block reach the registers. Changed under
 * both locks.
 */
enum __GioServeState {
    __GioServeOff,
    __GioServeOn
};

/**
 * @brief Whether deviced uses the block as a GPIO controller, which is from a
 * successful DeviceControllerEnable until DeviceControllerDisable succeeds or
 * finds the controller already ended.
 */
enum __GioControllerState {
    __GioControllerOff,
    __GioControllerOn
};

/**
 * @brief One registered GPIO block.
 * Header is keyed by the deviced device ID. Block.Registers points to
 * Registers once the window is attached.
 */
struct __GioDevice {
    element_t                 Header;
    GioBlock_t                Block;
    DeviceIo_t                Registers;
    enum __GioSetupStage      Stage;
    enum __GioServeState      Serve;
    enum __GioControllerState Controller;
};

static list_t            g_devices = LIST_INIT;
static struct usched_mtx g_lock;
static struct usched_mtx g_serviceLock;
static bool              g_protocolRegistered;

/////////////////////////////////////////////////////////////////////////////
// Device list and serving state.

static void
__SetServe(
    _In_ struct __GioDevice*  device,
    _In_ enum __GioServeState serve)
{
    // Taking g_serviceLock waits for a request that still runs.
    usched_mtx_lock(&g_serviceLock);
    device->Serve = serve;
    usched_mtx_unlock(&g_serviceLock);
}

static void
__AddDevice(
    _In_ struct __GioDevice* device)
{
    usched_mtx_lock(&g_serviceLock);
    list_append(&g_devices, &device->Header);
    usched_mtx_unlock(&g_serviceLock);
}

static void
__RemoveDevice(
    _In_ struct __GioDevice* device)
{
    usched_mtx_lock(&g_serviceLock);
    list_remove(&g_devices, &device->Header);
    usched_mtx_unlock(&g_serviceLock);
}

// g_lock or g_serviceLock must be held.
static struct __GioDevice*
__FindDevice(
    _In_ uuid_t deviceId)
{
    return list_find_value(&g_devices, (void*)(uintptr_t)deviceId);
}

GioBlock_t*
GioDeviceLockServing(
    _In_ uuid_t deviceId)
{
    struct __GioDevice* device;

    // The lock is taken whether the block serves or not, so the caller
    // always has one GioDeviceUnlock to make.
    usched_mtx_lock(&g_serviceLock);
    device = __FindDevice(deviceId);
    if (device == NULL || device->Serve != __GioServeOn) {
        return NULL;
    }
    return &device->Block;
}

void
GioDeviceUnlock(void)
{
    usched_mtx_unlock(&g_serviceLock);
}

/////////////////////////////////////////////////////////////////////////////
// Setup and teardown. g_lock must be held for all of these.

static oserr_t
__ReadLayout(
    _In_ struct __GioDevice* device)
{
    DeviceFirmwareNode_t node;
    oserr_t              oserr;

    oserr = DeviceFirmwareNodeRead(device->Block.DeviceId, &node);
    if (oserr != OS_EOK) {
        ERROR("BRCMSTB-GPIO %u: reading the firmware node failed: %u", device->Block.DeviceId, oserr);
        return oserr;
    }

    oserr = GioDescribe(&device->Block, &node);
    DeviceFirmwareNodeDestroy(&node);
    return oserr;
}

static oserr_t
__AcquireRegisters(
    _In_ struct __GioDevice* device)
{
    struct DeviceResources resources;
    uuid_t                 deviceId = device->Block.DeviceId;
    oserr_t                oserr;

    oserr = DeviceGetResources(deviceId, &resources);
    if (oserr != OS_EOK) {
        ERROR("BRCMSTB-GPIO %u: reading the device resources failed: %u", deviceId, oserr);
        return oserr;
    }

    if (resources.Count < 1) {
        ERROR("BRCMSTB-GPIO %u: the device has no register window", deviceId);
        return OS_ENOTSUPPORTED;
    }

    // The window is checked before it is mapped, so a short one is never
    // acquired.
    device->Registers = resources.Registers[0];
    oserr = GioAttach(&device->Block, &device->Registers);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = DeviceIoAcquire(&device->Registers);
    if (oserr != OS_EOK) {
        ERROR("BRCMSTB-GPIO %u: acquiring the register window failed: %u", deviceId, oserr);
        device->Block.Registers = NULL;
        return oserr;
    }
    device->Stage = __GioStageRegisters;
    return OS_EOK;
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
        ERROR("BRCMSTB-GPIO: registering the GPIO controller protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    g_protocolRegistered = true;
    return OS_EOK;
}

static oserr_t
__StartDevice(
    _In_ struct __GioDevice* device)
{
    uuid_t  deviceId = device->Block.DeviceId;
    oserr_t oserr;

    oserr = __ReadLayout(device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = DeviceSetStage(deviceId, DevicePrepare);
    if (oserr != OS_EOK) {
        ERROR("BRCMSTB-GPIO %u: preparing the device failed: %u", deviceId, oserr);
        return oserr;
    }
    device->Stage = __GioStagePrepared;

    oserr = __AcquireRegisters(device);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __RegisterProtocol();
    if (oserr != OS_EOK) {
        return oserr;
    }

    __SetServe(device, __GioServeOn);
    oserr = DeviceControllerEnable(deviceId, DEVICE_CONTROLLER_GPIO);
    if (oserr != OS_EOK) {
        ERROR("BRCMSTB-GPIO %u: enabling the GPIO controller failed: %u", deviceId, oserr);
        return oserr;
    }
    device->Controller = __GioControllerOn;

    NOTICE("BRCMSTB-GPIO %u: serving %u banks of GPIO lines", deviceId, device->Block.BankCount);
    return OS_EOK;
}

static oserr_t
__StopDevice(
    _In_ struct __GioDevice* device)
{
    uuid_t  deviceId = device->Block.DeviceId;
    oserr_t oserr;

    // deviced must stop sending requests before the block stops serving,
    // or the requests it still sends would fail.
    if (device->Controller == __GioControllerOn) {
        oserr = DeviceControllerDisable(deviceId, DEVICE_CONTROLLER_GPIO);
        if (oserr != OS_EOK && oserr != OS_ENOENT) {
            WARNING("BRCMSTB-GPIO %u: disabling the GPIO controller failed: %u, the block keeps serving",
                    deviceId, oserr);
            return oserr;
        }
        device->Controller = __GioControllerOff;
    }

    __SetServe(device, __GioServeOff);

    if (device->Stage >= __GioStageRegisters) {
        oserr = DeviceIoRelease(&device->Registers);
        if (oserr != OS_EOK) {
            ERROR("BRCMSTB-GPIO %u: releasing the register window failed: %u", deviceId, oserr);
            return oserr;
        }
        device->Block.Registers = NULL;
        device->Stage = __GioStagePrepared;
    }

    // The block was never started, so DeviceStop undoes DevicePrepare.
    if (device->Stage >= __GioStagePrepared) {
        oserr = DeviceSetStage(deviceId, DeviceStop);
        if (oserr != OS_EOK) {
            ERROR("BRCMSTB-GPIO %u: stopping the device failed: %u", deviceId, oserr);
            return oserr;
        }
        device->Stage = __GioStageNone;
    }
    return OS_EOK;
}

// Tears a block down and frees it, or keeps it on the list when a step fails.
static oserr_t
__ReleaseDevice(
    _In_ struct __GioDevice* device)
{
    uuid_t  deviceId = device->Block.DeviceId;
    oserr_t oserr;

    oserr = __StopDevice(device);
    if (oserr != OS_EOK) {
        WARNING("BRCMSTB-GPIO %u: teardown did not finish (%u), the block stays registered", deviceId, oserr);
        return oserr;
    }

    __RemoveDevice(device);
    free(device);
    NOTICE("BRCMSTB-GPIO %u: device released", deviceId);
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Entry points for main.c.

void
GioDeviceInitialize(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_serviceLock, USCHED_MUTEX_PLAIN);
}

void
GioDeviceRegister(
    _In_ uuid_t deviceId)
{
    struct __GioDevice* device;
    oserr_t             oserr;

    usched_mtx_lock(&g_lock);
    if (__FindDevice(deviceId) != NULL) {
        WARNING("BRCMSTB-GPIO %u: device is already registered", deviceId);
        usched_mtx_unlock(&g_lock);
        return;
    }

    device = calloc(1, sizeof(struct __GioDevice));
    if (device == NULL) {
        ERROR("BRCMSTB-GPIO %u: allocating the device state failed", deviceId);
        usched_mtx_unlock(&g_lock);
        return;
    }

    ELEMENT_INIT(&device->Header, (void*)(uintptr_t)deviceId, device);
    device->Block.DeviceId = deviceId;
    __AddDevice(device);

    oserr = __StartDevice(device);
    if (oserr != OS_EOK) {
        ERROR("BRCMSTB-GPIO %u: setup failed: %u", deviceId, oserr);
        (void)__ReleaseDevice(device);
    }
    usched_mtx_unlock(&g_lock);
}

oserr_t
GioDeviceUnregister(
    _In_ uuid_t deviceId)
{
    struct __GioDevice* device;
    oserr_t             oserr = OS_ENOENT;

    usched_mtx_lock(&g_lock);
    device = __FindDevice(deviceId);
    if (device != NULL) {
        oserr = __ReleaseDevice(device);
    }
    usched_mtx_unlock(&g_lock);
    return oserr;
}

void
GioDeviceReleaseAll(void)
{
    element_t* element;
    element_t* next;

    // One attempt per block. A block that is freed leaves the list, so the
    // next element is taken first.
    usched_mtx_lock(&g_lock);
    for (element = g_devices.head; element != NULL; element = next) {
        struct __GioDevice* device = element->value;

        next = element->next;
        if (__ReleaseDevice(device) != OS_EOK) {
            ERROR("BRCMSTB-GPIO %u: teardown did not finish, the block keeps its resources",
                  device->Block.DeviceId);
        }
    }
    usched_mtx_unlock(&g_lock);
}
