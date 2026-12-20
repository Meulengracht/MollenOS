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
 * Shared controller-device host for platform drivers.
 *
 * Manages the device list, the two-lock serving boundary, the setup and
 * teardown order, protocol registration, and controller enable/disable calls
 * to deviced. Individual drivers supply callbacks for firmware decoding,
 * register range selection, read-only setup checks, and register restore.
 *
 * Setup order for one device:
 * 1. Operations.Describe (optional). Reads firmware data and fills State.
 *    May override ControllerKinds and Protocol.
 * 2. DeviceSetStage(DevicePrepare). Drivers using this host do no DMA, so
 *    DeviceStart is never called.
 * 3. Operations.SelectRanges (optional). Copies register ranges into Ranges
 *    and sets RangeCount. Each range is then mapped with DeviceIoAcquire.
 * 4. Operations.PostAcquire (optional). Runs read-only checks on the ranges.
 * 5. Registers each entry in device->Protocols with the module's IPC server
 *    (once per protocol pointer).
 * 6. Sets Serve to PlatformControllerServeOn before enabling the controller,
 *    because deviced may send requests before DeviceControllerEnable returns.
 * 7. Calls DeviceControllerEnable when ControllerKinds is non-zero.
 * 8. Operations.OnStarted (optional).
 *
 * Teardown runs in reverse order and leaves the device registered at the step
 * that failed, so the next unregister or unload retries from that step:
 * 1. Calls DeviceControllerDisable when Enabled is on. OS_ENOENT counts as
 *    already ended. Any other error keeps Serve on and returns the error.
 * 2. Sets Serve to PlatformControllerServeOff under ServiceLock, waiting for
 *    any running request to finish.
 * 3. Operations.Restore (optional), while ranges stay mapped.
 * 4. Releases Ranges from last to first with DeviceIoRelease.
 * 5. Calls DeviceSetStage(DeviceStop) when Stage is prepared.
 *
 * Locking order: Lock, then ServiceLock. ServiceLock is never held across a
 * call to deviced or a driver hook that may call deviced.
 */

#ifndef __PLATFORM_CONTROLLER_HOST_H__
#define __PLATFORM_CONTROLLER_HOST_H__

#include <ddk/io.h>
#include <ds/list.h>
#include <gracht/server.h>
#include <os/osdefs.h>
#include <os/usched/mutex.h>
#include <stddef.h>
#include <stdint.h>

#define PLATFORM_CONTROLLER_MAX_RANGES    4U
#define PLATFORM_CONTROLLER_MAX_PROTOCOLS 4U

/**
 * @brief Device staging state tracked for teardown.
 */
enum PlatformControllerSetupStage {
    PlatformControllerStageNone = 0,
    PlatformControllerStagePrepared
};

/**
 * @brief Whether incoming IPC requests for a device are served.
 */
enum PlatformControllerServeState {
    PlatformControllerServeOff = 0,
    PlatformControllerServeOn
};

/**
 * @brief Whether deviced currently treats the device as an enabled controller.
 */
enum PlatformControllerEnableState {
    PlatformControllerEnableOff = 0,
    PlatformControllerEnableOn
};

typedef struct PlatformControllerDevice PlatformControllerDevice_t;

/**
 * @brief Driver-specific hooks called during device setup and teardown.
 * Any hook pointer may be NULL.
 */
typedef struct PlatformControllerOperations {
    oserr_t (*Describe)(PlatformControllerDevice_t* device, void* context);
    oserr_t (*SelectRanges)(PlatformControllerDevice_t* device);
    void    (*PostAcquire)(PlatformControllerDevice_t* device);
    oserr_t (*Restore)(PlatformControllerDevice_t* device);
    void    (*OnStarted)(PlatformControllerDevice_t* device);
} PlatformControllerOperations_t;

/**
 * @brief One registered controller device managed by a platform host.
 * Header is keyed by DeviceId. State points to StateSize zero-initialized
 * bytes allocated with this record, or NULL when StateSize is 0.
 */
struct PlatformControllerDevice {
    element_t                          Header;
    uuid_t                             DeviceId;
    uint32_t                           ControllerKinds;
    gracht_protocol_t*                 Protocols[PLATFORM_CONTROLLER_MAX_PROTOCOLS];
    uint32_t                           ProtocolCount;
    DeviceIo_t                         Ranges[PLATFORM_CONTROLLER_MAX_RANGES];
    uint32_t                           RangeCount;
    uint32_t                           RangesAcquired;
    enum PlatformControllerSetupStage  Stage;
    enum PlatformControllerServeState  Serve;
    enum PlatformControllerEnableState Enabled;
    void*                              State;
};

/**
 * @brief Per-driver host state holding the device list and lifecycle locks.
 */
typedef struct PlatformControllerHost {
    const char*                    LogTag;
    size_t                         StateSize;
    uint32_t                       DefaultControllerKinds;
    gracht_protocol_t*             DefaultProtocol;
    PlatformControllerOperations_t Operations;
    list_t                         Devices;
    struct usched_mtx              Lock;
    struct usched_mtx              ServiceLock;
    gracht_protocol_t*             RegisteredProtocols[PLATFORM_CONTROLLER_MAX_PROTOCOLS];
    uint32_t                       RegisteredProtocolCount;
} PlatformControllerHost_t;

/**
 * @brief Initialize a controller host. Must be called once before any other
 * operation on host.
 *
 * @param host                   Host structure to initialize.
 * @param logTag                 Prefix used in log messages (for example "RP1").
 * @param stateSize              Bytes allocated for each device's State, or 0.
 * @param defaultControllerKinds Default flags passed to DeviceControllerEnable.
 * @param defaultProtocol        Default IPC contract registered before serving, or NULL.
 * @param operations             Driver callbacks, or NULL.
 */
__EXTERN void
PlatformControllerHostInitialize(
    _In_ PlatformControllerHost_t*             host,
    _In_ const char*                           logTag,
    _In_ size_t                                stateSize,
    _In_ uint32_t                              defaultControllerKinds,
    _In_ gracht_protocol_t*                    defaultProtocol,
    _In_ const PlatformControllerOperations_t* operations);

/**
 * @brief Append a gracht server protocol to register before device serves.
 * Intended for Operations.Describe when one driver hosts devices with
 * different or multiple contracts.
 *
 * @param device   Device record passed to Operations.Describe.
 * @param protocol Protocol pointer to register (NULL is ignored).
 * @return OS_EOK, or OS_ENOTSUPPORTED when the device protocol list is full.
 */
__EXTERN oserr_t
PlatformControllerDeviceAddProtocol(
    _In_ PlatformControllerDevice_t* device,
    _In_ gracht_protocol_t*          protocol);

/**
 * @brief Register the driver contract protocol with the module's IPC server.
 *
 * @param logTag   Prefix used in error messages.
 * @param protocol Driver protocol structure (typically ctt_driver_server_protocol).
 * @return OS_EOK on success, or OS_EUNKNOWN when gracht rejects the protocol.
 */
__EXTERN oserr_t
PlatformControllerRegisterDriverProtocol(
    _In_ const char*        logTag,
    _In_ gracht_protocol_t* protocol);

/**
 * @brief Add a device to host and run its setup sequence.
 * Duplicate registrations are logged and ignored. A failed setup is logged
 * and torn down. If teardown fails, the device remains listed for retry.
 *
 * @param host     Initialized controller host.
 * @param deviceId Device ID supplied by deviced.
 * @param context  Opaque pointer passed to Operations.Describe.
 */
__EXTERN void
PlatformControllerRegister(
    _In_ PlatformControllerHost_t* host,
    _In_ uuid_t                    deviceId,
    _In_ void*                     context);

/**
 * @brief Tear down a device and remove it from host.
 *
 * @param host     Initialized controller host.
 * @param deviceId Device ID supplied by deviced.
 * @return OS_EOK when released, OS_ENOENT if unknown, or the failing step error.
 */
__EXTERN oserr_t
PlatformControllerUnregister(
    _In_ PlatformControllerHost_t* host,
    _In_ uuid_t                    deviceId);

/**
 * @brief Attempt one teardown pass for every registered device, used on unload.
 * Devices whose teardown fails are logged and remain registered.
 *
 * @param host Initialized controller host.
 */
__EXTERN void
PlatformControllerReleaseAll(
    _In_ PlatformControllerHost_t* host);

/**
 * @brief Acquire ServiceLock and return device if it is currently serving.
 * ServiceLock is always acquired, even when NULL is returned, so every call
 * must be paired with exactly one PlatformControllerUnlock.
 *
 * @param host     Initialized controller host.
 * @param deviceId Device ID named in the incoming request.
 * @return Device record when found and serving, otherwise NULL.
 */
__EXTERN PlatformControllerDevice_t*
PlatformControllerLockServing(
    _In_ PlatformControllerHost_t* host,
    _In_ uuid_t                    deviceId);

/**
 * @brief Release ServiceLock taken by PlatformControllerLockServing.
 *
 * @param host Initialized controller host.
 */
__EXTERN void
PlatformControllerUnlock(
    _In_ PlatformControllerHost_t* host);

#endif //!__PLATFORM_CONTROLLER_HOST_H__
