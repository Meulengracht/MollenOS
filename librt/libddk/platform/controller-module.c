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
 * The module of a platform driver: the entry points and the driver contract
 * handlers that PLATFORM_CONTROLLER_MODULE passes on, and the one controller
 * host of the module. See controller-module.h.
 */

#include <os/syslog.h>

#include <ddk/platform/controller-module.h>

static PlatformControllerHost_t          g_host;
static const PlatformControllerModule_t* g_module;

oserr_t
PlatformControllerModuleLoad(
    _In_ const PlatformControllerModule_t* module)
{
    g_module = module;
    PlatformControllerHostInitialize(&g_host, module->LogTag, module->Types, module->TypeCount);

    // deviced registers devices through the driver protocol. The contracts
    // of a device follow once it is set up.
    return PlatformControllerRegisterDriverProtocol(module->LogTag, &ctt_driver_server_protocol);
}

void
PlatformControllerModuleUnload(void)
{
    // Runs once, when the module stops (the driver contract's stop request
    // or exit). Every device is torn down.
    PlatformControllerReleaseAll(&g_host);
}

oserr_t
PlatformControllerModuleEvent(
    _In_ struct ioset_event* event)
{
    // A platform driver uses no interrupts. Everything belongs to the IPC
    // server.
    (void)event;
    return OS_ENOENT;
}

oserr_t
PlatformControllerModuleRemoveDevice(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    (void)deviceId;
    (void)reason;
    return OS_ENOTSUPPORTED;
}

void
PlatformControllerModuleRegisterDevice(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    const char* path;

    (void)message;

    if (g_module->Description == PlatformControllerDescriptionAcpi) {
        if (description->content_type != SYS_DEVICE_CONTENT_ACPI) {
            ERROR("%s: device of content type %u is not an ACPI device",
                  g_module->LogTag, (unsigned int)description->content_type);
            return;
        }

        // The type is found by the _HID and _CIDs deviced matched the manifest
        // with. The path is only for the log, and Describe copies it.
        path = description->content.acpi.path != NULL ? description->content.acpi.path : "-";
        PlatformControllerRegister(
            &g_host,
            description->content.acpi.id,
            PlatformControllerIdentityAcpi,
            (const char*)description->content.acpi.ids,
            description->content.acpi.ids_count,
            path
        );
        return;
    }

    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR("%s: device of content type %u is not a platform device",
              g_module->LogTag, (unsigned int)description->content_type);
        return;
    }
    // The type is found by the compatible list of the device's node, which
    // deviced copies into the description in the order of the node.
    PlatformControllerRegister(
        &g_host,
        description->content.platform.id,
        PlatformControllerIdentityCompatible,
        (const char*)description->content.platform.compatibles,
        description->content.platform.compatibles_count,
        NULL
    );
}

void
PlatformControllerModuleGetDeviceProtocols(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 deviceId)
{
    // deviced learns that the device is a controller from
    // DeviceControllerEnable, so nothing is published here.
    (void)message;
    (void)deviceId;
}

void
PlatformControllerModuleIoctl(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 deviceId,
    _In_ unsigned int           request,
    _In_ const uint8_t*         data,
    _In_ uint32_t               count)
{
    int result;

    (void)deviceId;
    (void)request;
    (void)data;
    (void)count;

    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
    if (result) {
        ERROR("%s: sending the ioctl answer failed: %i", g_module->LogTag, result);
    }
}

PlatformControllerDevice_t*
PlatformControllerModuleLock(
    _In_ uuid_t deviceId)
{
    return PlatformControllerLockServing(&g_host, deviceId);
}

void
PlatformControllerModuleUnlock(
    _In_ PlatformControllerDevice_t* device)
{
    PlatformControllerUnlock(&g_host, device);
}

void
PlatformControllerModuleLogUnsentAnswer(
    _In_ uuid_t      deviceId,
    _In_ const char* answer,
    _In_ int         result)
{
    if (result != 0) {
        ERROR("%s %u: sending the %s answer failed: %i", g_host.LogTag, deviceId, answer, result);
    }
}

PlatformControllerHost_t*
PlatformControllerModuleHost(void)
{
    return &g_host;
}
