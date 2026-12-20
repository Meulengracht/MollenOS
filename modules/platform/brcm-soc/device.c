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
 * Broadcom SoC device list: GPIO-specific hooks on top of the shared
 * platform controller host (modules/platform/common/controller-host.c).
 * Every device on the list is a GPIO block of the BCM2712, the only kind of
 * block the module serves today.
 *
 * The shared host manages the device list, the two-lock serving boundary,
 * setup and teardown order, protocol registration, and controller enable or
 * disable calls. No line is read or changed during setup. Lines keep what
 * the boot firmware set until deviced asks for a change.
 *
 * There is no DeviceStart. That stage lets a device do DMA, and a GPIO block
 * does none. DevicePrepare already gives access to the registers, and
 * DeviceControllerEnable only needs a prepared device. On the BCM2712 every
 * peripheral has a DMA route, so deviced refuses DeviceStart with
 * OS_ECANCELLED for a driver that never opened a DMA context. The first
 * Compute Module 5 run failed that way.
 */

#include <controller-host.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>

#include <ctt_gpio_service_server.h>

#include "device.h"

static PlatformControllerHost_t g_host;

static oserr_t
__GioDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ void*                       context)
{
    GioBlock_t*          block = device->State;
    DeviceFirmwareNode_t node;
    oserr_t              oserr;

    (void)context;
    block->DeviceId = device->DeviceId;

    oserr = DeviceFirmwareNodeRead(block->DeviceId, &node);
    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: reading the firmware node failed: %u", block->DeviceId, oserr);
        return oserr;
    }

    oserr = GioDescribe(block, &node);
    DeviceFirmwareNodeDestroy(&node);
    return oserr;
}

static oserr_t
__GioSelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    GioBlock_t*            block = device->State;
    struct DeviceResources resources;
    uuid_t                 deviceId = device->DeviceId;
    oserr_t                oserr;

    oserr = DeviceGetResources(deviceId, &resources);
    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: reading the device resources failed: %u", deviceId, oserr);
        return oserr;
    }

    if (resources.Count < 1) {
        ERROR("BRCM-SOC %u: the device has no register window", deviceId);
        return OS_ENOTSUPPORTED;
    }

    // Check the window before DeviceIoAcquire maps it so a short window is
    // never acquired.
    device->Ranges[0] = resources.Registers[0];
    oserr = GioAttach(block, &device->Ranges[0]);
    if (oserr != OS_EOK) {
        return oserr;
    }

    device->RangeCount = 1;
    return OS_EOK;
}

static oserr_t
__GioRestore(
    _In_ PlatformControllerDevice_t* device)
{
    GioBlock_t* block = device->State;

    block->Registers = NULL;
    return OS_EOK;
}

static void
__GioOnStarted(
    _In_ PlatformControllerDevice_t* device)
{
    GioBlock_t* block = device->State;

    NOTICE("BRCM-SOC %u: serving %u banks of GPIO lines", device->DeviceId, block->BankCount);
}

static const PlatformControllerOperations_t g_gioOperations = {
    .Describe = __GioDescribe,
    .SelectRanges = __GioSelectRanges,
    .PostAcquire = NULL,
    .Restore = __GioRestore,
    .OnStarted = __GioOnStarted
};

void
GioDeviceInitialize(void)
{
    PlatformControllerHostInitialize(
        &g_host,
        "BRCM-SOC",
        sizeof(GioBlock_t),
        DEVICE_CONTROLLER_GPIO,
        &ctt_gpio_server_protocol,
        &g_gioOperations);
}

void
GioDeviceRegister(
    _In_ uuid_t deviceId)
{
    PlatformControllerRegister(&g_host, deviceId, NULL);
}

oserr_t
GioDeviceUnregister(
    _In_ uuid_t deviceId)
{
    return PlatformControllerUnregister(&g_host, deviceId);
}

void
GioDeviceReleaseAll(void)
{
    PlatformControllerReleaseAll(&g_host);
}

GioBlock_t*
GioDeviceLockServing(
    _In_ uuid_t deviceId)
{
    PlatformControllerDevice_t* device;

    device = PlatformControllerLockServing(&g_host, deviceId);
    if (device == NULL) {
        return NULL;
    }
    return device->State;
}

void
GioDeviceUnlock(void)
{
    PlatformControllerUnlock(&g_host);
}
