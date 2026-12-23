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
 * to deviced. A driver describes the kinds of device it serves in a table of
 * block types (PlatformControllerBlockType_t). Each type names how a device
 * is matched, the state the driver keeps for it, the options it selects, the
 * hooks of its setup and teardown, and one table of chip functions for each
 * contract it serves (controller-contracts.h). The controller kinds and the
 * contracts of a type follow from those tables. A type whose contract has no
 * table here does that part itself, in its Check hook.
 *
 * Which type a device gets: the table is searched with the identity list of
 * the description that deviced sends with register_device: the compatible
 * list of a platform device, in the order of its device tree node, or the
 * _HID and _CIDs of an ACPI device, the same list deviced matched the
 * manifest with. The first entry of the list that names a type decides. A
 * device that matches no type is refused before anything is set up. The
 * host reads no firmware node. A type whose hooks need properties of the
 * node reads it in Describe.
 *
 * Setup order for one device:
 * 1. Operations.Describe (optional). Gets the context of
 *    PlatformControllerRegister. Fills State.
 * 2. DeviceSetStage(DevicePrepare).
 * 3. Operations.SelectRanges (optional). Copies register ranges into Ranges
 *    and sets RangeCount. Each range is then mapped with DeviceIoAcquire.
 *    With PlatformControllerRangesOptional a range that cannot be mapped is
 *    logged, and the device goes on with the ranges mapped before it.
 * 4. With PlatformControllerStartDma: Operations.OpenDma (optional), then
 *    DeviceSetStage(DeviceStart). Without it DeviceStart is never called:
 *    DevicePrepare already gives access to the registers, and on the
 *    BCM2712 deviced refuses DeviceStart for a device without a DMA context.
 * 5. Operations.Check (optional). Checks the device once it can be used,
 *    such as reading registers or asking the firmware for its revision. A
 *    failure ends the setup.
 * 6. Registers the protocol of each contract table of the type with the
 *    module's IPC server (once per protocol pointer).
 * 7. Sets Serve to PlatformControllerServeOn before enabling the controller,
 *    because deviced may send requests before DeviceControllerEnable returns.
 * 8. Calls DeviceControllerEnable when ControllerKinds is non-zero. With
 *    PlatformControllerEnableEachKind an OS_ENOENT for the set makes the
 *    host enable each kind on its own and leave out the kinds deviced has
 *    nothing behind.
 * 9. Operations.OnStarted (optional).
 *
 * Teardown runs in reverse order. It runs when the module stops (OnUnload),
 * and after a failed setup. Each step runs once. A step that fails ends the
 * teardown of that device: it is logged, and the device keeps its record and
 * what was not released. Nothing tries again, except that the module stop
 * makes one more attempt for a device whose setup failed and whose teardown
 * did not finish.
 * 1. Operations.CanStop (optional), with the device's ServeLock held. A
 *    refusal keeps the device serving.
 * 2. Calls DeviceControllerDisable when Enabled is on. OS_ENOENT counts as
 *    already ended. Any other error keeps Serve on.
 * 3. Sets Serve to PlatformControllerServeOff under the device's ServeLock,
 *    waiting for a running request of the device to finish.
 * 4. Operations.Restore (optional), once Describe succeeded, while the ranges
 *    stay mapped.
 * 5. With PlatformControllerStartDma: Operations.CloseDma (optional), once
 *    the device was prepared.
 * 6. Releases Ranges from last to first with DeviceIoRelease.
 * 7. Calls DeviceSetStage(DeviceStop) when the device was prepared.
 * Then the record is unlinked, and freed once no request holds it.
 *
 * Locks:
 * - Lock serializes setup and teardown, which call deviced.
 * - ListLock protects the device list and the Users count of each record.
 *   It is held only for a lookup, a change of the list or of Users, and
 *   never across a call to deviced, a hook or a chip function.
 * - ServeLock, one per device, serializes the requests of that device and
 *   guards its Serve state. A request holds it while its chip function runs.
 *   Requests of different devices run at the same time, so chip state that
 *   two devices share needs a lock of its own in the driver.
 * Order: Lock, then ServeLock or ListLock. ListLock and a ServeLock are never
 * held together: a request lets go of ListLock before it takes the device's
 * ServeLock, and of ServeLock before it takes ListLock again. Only CanStop
 * and the chip functions run with a ServeLock held.
 *
 * Lifetime: a request counts itself in the record's Users under ListLock
 * before it lets go of the list, and leaves Users under ListLock after it
 * let go of ServeLock. Teardown unlinks the record under ListLock and waits
 * on UsersDone until Users is 0, so the record is never freed while a request
 * of it runs, also while the module stops (libcrt still handles requests
 * then).
 */

#ifndef __PLATFORM_CONTROLLER_HOST_H__
#define __PLATFORM_CONTROLLER_HOST_H__

#include <controller-contracts.h>
#include <ddk/io.h>
#include <ds/list.h>
#include <gracht/server.h>
#include <os/osdefs.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>
#include <stddef.h>
#include <stdint.h>

#define PLATFORM_CONTROLLER_MAX_RANGES    4U
// One protocol for each contract of controller-contracts.h.
#define PLATFORM_CONTROLLER_MAX_PROTOCOLS 6U

/**
 * @brief Which identities of a device the block types are matched with.
 */
enum PlatformControllerIdentity {
    // The device tree "compatible" list of a platform device. Matched with
    // the Compatible of the types.
    PlatformControllerIdentityCompatible = 0,
    // The _HID, then each _CID, of an ACPI device. Matched with the AcpiId
    // of the types.
    PlatformControllerIdentityAcpi
};

/**
 * @brief How far the setup of a device came, so teardown undoes only that.
 * Each stage includes the ones before it.
 */
enum PlatformControllerSetupStage {
    // Nothing is set up.
    PlatformControllerStageNone = 0,
    // Operations.Describe succeeded, so State is filled.
    PlatformControllerStageDescribed,
    // DevicePrepare succeeded and DeviceStop has not.
    PlatformControllerStagePrepared,
    // DeviceStart succeeded (PlatformControllerStartDma only).
    PlatformControllerStageStarted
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

/**
 * @brief Whether a device does DMA and needs DeviceStart.
 */
enum PlatformControllerStartMode {
    // The device does no DMA. It stays at DevicePrepare.
    PlatformControllerStartNone = 0,
    // The device does DMA. Operations.OpenDma sets up its DMA memory before
    // DeviceStart, and Operations.CloseDma frees it in teardown.
    PlatformControllerStartDma
};

/**
 * @brief How the controller kinds of a device are enabled in deviced.
 */
enum PlatformControllerEnableMode {
    // All kinds in one DeviceControllerEnable. Any refusal ends the setup.
    PlatformControllerEnableAll = 0,
    // All kinds in one call first. When deviced answers OS_ENOENT (it has
    // nothing behind one of the kinds), each kind is enabled on its own, and
    // a kind that gets OS_ENOENT is logged and left out. ControllerKinds then
    // holds the kinds deviced accepted. The setup fails when no kind is left.
    PlatformControllerEnableEachKind
};

/**
 * @brief Whether a device can serve without its register ranges.
 */
enum PlatformControllerRangeMode {
    // Every range must be mapped. A failed DeviceIoAcquire ends the setup.
    PlatformControllerRangesRequired = 0,
    // A range that cannot be mapped is logged, and the ranges after it are
    // not mapped either. The device serves with the RangesAcquired ranges
    // mapped before it, so its hooks must check RangesAcquired.
    PlatformControllerRangesOptional
};

typedef struct PlatformControllerDevice PlatformControllerDevice_t;

/**
 * @brief The hooks of one block type, called during setup and teardown. Any
 * hook pointer may be NULL. Every hook runs with the host's Lock held, and
 * all but CanStop may call deviced.
 */
typedef struct PlatformControllerOperations {
    // Fills State. context is the pointer given to PlatformControllerRegister.
    // A type that needs properties of its firmware node reads it here.
    oserr_t (*Describe)(PlatformControllerDevice_t* device, const void* context);
    // Copies register ranges into Ranges and sets RangeCount. Runs after
    // DevicePrepare. Checks each range before it is mapped.
    oserr_t (*SelectRanges)(PlatformControllerDevice_t* device);
    // PlatformControllerStartDma only: sets up the DMA memory of the device,
    // after its ranges are mapped and before DeviceStart.
    oserr_t (*OpenDma)(PlatformControllerDevice_t* device);
    // Checks the device once the ranges are mapped and, with
    // PlatformControllerStartDma, the device is started. Changes no state
    // of the hardware. May change ControllerKinds, which the host enables
    // later: a type can leave out a kind its device does not have, and a type
    // without a contract table for its contract sets the kind here. Such a
    // type also registers its protocol and makes the device ready for
    // requests here, as the host does neither for it. A failure ends the
    // setup.
    oserr_t (*Check)(PlatformControllerDevice_t* device);
    // Runs last in the setup, after the controller is enabled.
    void    (*OnStarted)(PlatformControllerDevice_t* device);
    // Runs first in the teardown, with the device's ServeLock held, so it
    // reads the state that requests of the device change. Must not call deviced. Any answer but
    // OS_EOK refuses the stop, and the device keeps serving.
    oserr_t (*CanStop)(PlatformControllerDevice_t* device);
    // Puts back the registers the device changed, while they stay mapped.
    oserr_t (*Restore)(PlatformControllerDevice_t* device);
    // PlatformControllerStartDma only: frees what OpenDma set up, also after
    // an OpenDma that failed part of the way.
    oserr_t (*CloseDma)(PlatformControllerDevice_t* device);
} PlatformControllerOperations_t;

/**
 * @brief One kind of device a driver serves, as one entry of its table. A
 * platform type is found by its Compatible, an ACPI type by its AcpiId.
 * Kind is the driver's own number for the type, which a test or a hook may
 * use to tell types apart. Two types may share a Kind when their State has
 * the same layout. StateSize bytes of State are allocated with each device
 * and start zeroed, and every chip function gets State.
 *
 * Each contract table that is set gives the type a controller kind and a
 * contract: Gpio DEVICE_CONTROLLER_GPIO, Clock DEVICE_CONTROLLER_CLOCK, Pins
 * DEVICE_CONTROLLER_PINS, Reset DEVICE_CONTROLLER_RESET, PowerDomain
 * DEVICE_CONTROLLER_POWER_DOMAIN and Firmware DEVICE_CONTROLLER_FIRMWARE. The
 * other contracts have no table. The I2C driver of the Raspberry Pi
 * (modules/serial/i2c/brcmstb) serves one of them, with a type that sets no
 * table, and its Check hook does what is written there.
 */
typedef struct PlatformControllerBlockType {
    uint32_t                               Kind;
    const char*                            Compatible;
    const char*                            AcpiId;
    size_t                                 StateSize;
    enum PlatformControllerStartMode       StartMode;
    enum PlatformControllerEnableMode      EnableMode;
    enum PlatformControllerRangeMode       RangeMode;
    PlatformControllerOperations_t         Operations;
    const PlatformGpioOperations_t*        Gpio;
    const PlatformClockOperations_t*       Clock;
    const PlatformPinsOperations_t*        Pins;
    const PlatformResetOperations_t*       Reset;
    const PlatformPowerDomainOperations_t* PowerDomain;
    const PlatformFirmwareOperations_t*    Firmware;
} PlatformControllerBlockType_t;

/**
 * @brief One registered controller device managed by a platform host.
 * Header is keyed by DeviceId. Type is the entry of the driver's table the
 * device matched. ControllerKinds starts as the kinds of the type's contract
 * tables. State points to Type->StateSize zeroed bytes allocated with this
 * record, or is NULL when StateSize is 0. ServeLock and Serve belong to the
 * requests of this device. Users counts the requests that hold the record,
 * under the host's ListLock.
 */
struct PlatformControllerDevice {
    element_t                            Header;
    uuid_t                               DeviceId;
    const PlatformControllerBlockType_t* Type;
    uint32_t                             ControllerKinds;
    DeviceIo_t                           Ranges[PLATFORM_CONTROLLER_MAX_RANGES];
    uint32_t                             RangeCount;
    uint32_t                             RangesAcquired;
    enum PlatformControllerSetupStage    Stage;
    struct usched_mtx                    ServeLock;
    enum PlatformControllerServeState    Serve;
    uint32_t                             Users;
    enum PlatformControllerEnableState   Enabled;
    void*                                State;
};

/**
 * @brief Per-driver host state holding the device list and lifecycle locks.
 */
typedef struct PlatformControllerHost {
    const char*                          LogTag;
    const PlatformControllerBlockType_t* Types;
    uint32_t                             TypeCount;
    list_t                               Devices;
    struct usched_mtx                    Lock;
    struct usched_mtx                    ListLock;
    struct usched_cnd                    UsersDone;
    gracht_protocol_t*                   RegisteredProtocols[PLATFORM_CONTROLLER_MAX_PROTOCOLS];
    uint32_t                             RegisteredProtocolCount;
} PlatformControllerHost_t;

/**
 * @brief Initialize a controller host. Must be called once before any other
 * operation on host.
 *
 * @param host      Host structure to initialize.
 * @param logTag    Prefix used in log messages (for example "RP1").
 * @param types     The driver's table of block types. Must stay valid while
 *                  the host is used.
 * @param typeCount Number of entries in types.
 */
__EXTERN void
PlatformControllerHostInitialize(
    _In_ PlatformControllerHost_t*            host,
    _In_ const char*                          logTag,
    _In_ const PlatformControllerBlockType_t* types,
    _In_ uint32_t                             typeCount);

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
 * @brief Find the block type of a device, add it to host and run its setup.
 * Duplicate registrations are logged and ignored. A device that matches no
 * type is logged and not added. A failed setup is logged and torn down. If
 * that teardown does not finish, the device stays listed, and the module stop
 * tries once more.
 *
 * @param host       Initialized controller host.
 * @param deviceId   Device ID supplied by deviced.
 * @param identity   What the identities of ids are.
 * @param ids        The identities of the device from its description, each
 *                   ended by a NUL byte, in the order of the firmware.
 * @param idsLength  Bytes in ids, the last NUL byte included. A list that is
 *                   empty or does not end with a NUL byte is refused.
 * @param context    Opaque pointer passed to Operations.Describe.
 */
__EXTERN void
PlatformControllerRegister(
    _In_ PlatformControllerHost_t*       host,
    _In_ uuid_t                          deviceId,
    _In_ enum PlatformControllerIdentity identity,
    _In_ const char*                     ids,
    _In_ uint32_t                        idsLength,
    _In_ const void*                     context);

/**
 * @brief Tear down every registered device, used when the module stops. A
 * device whose teardown does not finish is logged and keeps its record and
 * what was not released, and the next device is torn down.
 *
 * @param host Initialized controller host.
 */
__EXTERN void
PlatformControllerReleaseAll(
    _In_ PlatformControllerHost_t* host);

/**
 * @brief Find a device for a request and take its ServeLock. The device is
 * returned only while it serves, with its ServeLock held and the request
 * counted in its Users, and must be given back with one
 * PlatformControllerUnlock. A request to another device does not wait for
 * this one.
 *
 * @param host     Initialized controller host.
 * @param deviceId Device ID named in the incoming request.
 * @return Device record when found and serving, otherwise NULL with nothing
 *         held.
 */
__EXTERN PlatformControllerDevice_t*
PlatformControllerLockServing(
    _In_ PlatformControllerHost_t* host,
    _In_ uuid_t                    deviceId);

/**
 * @brief Give back a device found by PlatformControllerLockServing: release
 * its ServeLock, then leave its Users. Does nothing for NULL.
 *
 * @param host   Initialized controller host.
 * @param device The device PlatformControllerLockServing returned, or NULL.
 */
__EXTERN void
PlatformControllerUnlock(
    _In_ PlatformControllerHost_t*   host,
    _In_ PlatformControllerDevice_t* device);

#endif //!__PLATFORM_CONTROLLER_HOST_H__
