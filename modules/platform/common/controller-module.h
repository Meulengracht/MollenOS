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
 * The module of a platform driver: its entry points and the driver contract
 * handlers (protocols/contracts/driver.gr), shared by every platform driver
 * (controller-module.c).
 *
 * A driver describes itself in one PlatformControllerModule_t and writes
 * PLATFORM_CONTROLLER_MODULE(module) once, in its own source file. The macro
 * defines OnLoad, OnUnload, OnEvent and OnDeviceRemove, which libcrt's module
 * runtime calls (librt/libcrt/module.c and module-dev.c), and the three driver
 * contract handlers that the generated ctt_driver server calls. They are
 * defined in the driver's own object, as hand-written ones would be, and each
 * passes the call on to controller-module.c. The stop and remove_device
 * requests of the driver contract stay with libcrt (module-dev.c), which runs
 * OnUnload and OnDeviceRemove.
 *
 * The module has one controller host (controller-host.h). The adapters of
 * the controller contracts (contract-<name>.c) reach it through
 * PlatformControllerModuleLock, which locks only the device of a request.
 */

#ifndef __PLATFORM_CONTROLLER_MODULE_H__
#define __PLATFORM_CONTROLLER_MODULE_H__

#include <controller-host.h>
#include <ctt_driver_service_server.h>
#include <ddk/devices/device.h>
#include <ioset.h>

/**
 * @brief Which device description the driver takes from register_device,
 * and what its block types get as the context of Operations.Describe.
 */
enum PlatformControllerDescription {
    // A platform device, described by its device tree node. Its types are
    // found by their Compatible in the description's compatible list.
    // Describe gets no context.
    PlatformControllerDescriptionPlatform = 0,
    // An ACPI device. Its types are found by their AcpiId in the
    // description's _HID and _CIDs. Describe gets its namespace path as the
    // context, or "-" when the description has none.
    PlatformControllerDescriptionAcpi
};

/**
 * @brief One platform driver: the prefix of its log lines, its table of
 * block types and the device description it takes.
 */
typedef struct PlatformControllerModule {
    const char*                          LogTag;
    const PlatformControllerBlockType_t* Types;
    uint32_t                             TypeCount;
    enum PlatformControllerDescription   Description;
} PlatformControllerModule_t;

/**
 * @brief OnLoad: initializes the module's host with the table of module and
 * registers the driver protocol with the module's IPC server.
 *
 * @param module The driver's description. Must stay valid while the module
 *               runs.
 * @return OS_EOK, or OS_EUNKNOWN when gracht rejects the driver protocol.
 */
__EXTERN oserr_t
PlatformControllerModuleLoad(
    _In_ const PlatformControllerModule_t* module);

/**
 * @brief OnUnload: tears every device down (PlatformControllerReleaseAll).
 */
__EXTERN void
PlatformControllerModuleUnload(void);

/**
 * @brief OnEvent: a platform driver has no events of its own, everything
 * belongs to the IPC server.
 *
 * @return OS_ENOENT.
 */
__EXTERN oserr_t
PlatformControllerModuleEvent(
    _In_ struct ioset_event* event);

/**
 * @brief OnDeviceRemove: the devices of the platform drivers are part of the
 * board, so none is removed while the system runs.
 *
 * @return OS_ENOTSUPPORTED.
 */
__EXTERN oserr_t
PlatformControllerModuleRemoveDevice(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason);

/**
 * @brief register_device: checks the kind of the description and sets the
 * device up (PlatformControllerRegister). A description of another kind is
 * logged and refused.
 */
__EXTERN void
PlatformControllerModuleRegisterDevice(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description);

/**
 * @brief get_device_protocols: deviced learns that a device is a controller
 * from DeviceControllerEnable, so nothing is published.
 */
__EXTERN void
PlatformControllerModuleGetDeviceProtocols(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 deviceId);

/**
 * @brief ioctl: a platform driver has no ioctls. Answers OS_ENOTSUPPORTED.
 */
__EXTERN void
PlatformControllerModuleIoctl(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 deviceId,
    _In_ unsigned int           request,
    _In_ const uint8_t*         data,
    _In_ uint32_t               count);

/**
 * @brief Find a device that serves and take its ServeLock
 * (PlatformControllerLockServing). Every call must be followed by one
 * PlatformControllerModuleUnlock with what it returned, also NULL. Used by
 * the contract adapters.
 *
 * @param deviceId Device that deviced names in a request.
 * @return The device with its ServeLock held, or NULL with nothing held when
 *         the driver has no such device or it does not serve requests at
 *         this time.
 */
__EXTERN PlatformControllerDevice_t*
PlatformControllerModuleLock(
    _In_ uuid_t deviceId);

/**
 * @brief Give back the device PlatformControllerModuleLock returned. Does
 * nothing for NULL.
 */
__EXTERN void
PlatformControllerModuleUnlock(
    _In_ PlatformControllerDevice_t* device);

/**
 * @brief Log an answer that could not be sent. A failed send cannot be
 * answered again, deviced runs into its own deadline for the request, so the
 * line only says why.
 *
 * @param deviceId Device of the request.
 * @param answer   Name of the answer, for example "GPIO level".
 * @param result   Result of the gracht response function. 0 logs nothing.
 */
__EXTERN void
PlatformControllerModuleLogUnsentAnswer(
    _In_ uuid_t      deviceId,
    _In_ const char* answer,
    _In_ int         result);

/**
 * @brief The host of the module, for tests and for the hooks of a driver.
 */
__EXTERN PlatformControllerHost_t*
PlatformControllerModuleHost(void);

/**
 * Defines the module entry points and the driver contract handlers of a
 * platform driver. module is a PlatformControllerModule_t defined in the
 * same file.
 */
#define PLATFORM_CONTROLLER_MODULE(module)                                                              \
    oserr_t OnLoad(void)                                                                               \
    {                                                                                                  \
        return PlatformControllerModuleLoad(&(module));                                                \
    }                                                                                                  \
    void OnUnload(void)                                                                                \
    {                                                                                                  \
        PlatformControllerModuleUnload();                                                              \
    }                                                                                                  \
    oserr_t OnEvent(struct ioset_event* event)                                                         \
    {                                                                                                  \
        return PlatformControllerModuleEvent(event);                                                   \
    }                                                                                                  \
    oserr_t OnDeviceRemove(uuid_t deviceId, enum DeviceRemoveReason reason)                            \
    {                                                                                                  \
        return PlatformControllerModuleRemoveDevice(deviceId, reason);                                 \
    }                                                                                                  \
    void ctt_driver_register_device_invocation(                                                        \
        struct gracht_message* message, const struct sys_device* description)                         \
    {                                                                                                  \
        PlatformControllerModuleRegisterDevice(message, description);                                  \
    }                                                                                                  \
    void ctt_driver_get_device_protocols_invocation(struct gracht_message* message, const uuid_t deviceId) \
    {                                                                                                  \
        PlatformControllerModuleGetDeviceProtocols(message, deviceId);                                 \
    }                                                                                                  \
    void ctt_driver_ioctl_invocation(                                                                  \
        struct gracht_message* message, const uuid_t deviceId, const unsigned int request,             \
        const uint8_t* data, const uint32_t count)                                                     \
    {                                                                                                  \
        PlatformControllerModuleIoctl(message, deviceId, request, data, count);                        \
    }

#endif //!__PLATFORM_CONTROLLER_MODULE_H__
