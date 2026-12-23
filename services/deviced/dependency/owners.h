/**
 * Copyright, Philip Meulengracht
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
 * Dependency owners: the operations an owner provides, the list of
 * registered owners that owners.c keeps for the whole machine, and the lock
 * that protects it. Every bus of deviced uses this one list, because all of
 * them read the same firmware tree and a node offset names the same node on
 * each of them.
 *
 * Terms used across deviced:
 * - Dependency: something a device needs before its driver can use it, such
 *   as a clock, a supply or a reset line. The firmware decoder lists them in
 *   the device's dependency plan (firmware/bindings/dependencies.h).
 * - Owner: the code that switches one kind of dependency of one firmware
 *   node, such as its clocks or its reset lines. It registers a table of
 *   operations for that node and that kind.
 * - Token: what an owner's Acquire returns for one device's use of one
 *   dependency. Release takes it back.
 * - Users: the number of tokens of an owner, a clock or a regulator that are
 *   not released yet. For an owner it also counts the reservations of
 *   acquires that are still running (see the locking rule below).
 * - Operation lock: the lock that one controller record or one regulator
 *   holds across one operation, its requests to drivers and its waits
 *   included. Only the operations of the same controller or the same
 *   regulator wait for each other.
 * - Prepared: the state of a device after DevicePrepare acquired every
 *   dependency of its plan. The device keeps its tokens until DeviceStop.
 * - Waiting: a device that is not given to a driver yet, because one of its
 *   dependencies has no owner.
 */

#ifndef __DEVICED_DEPENDENCY_OWNERS_H__
#define __DEVICED_DEPENDENCY_OWNERS_H__

#include <firmware/bindings/dependencies.h>

/**
 * Locking rule of the dependency layer (services/deviced/dependency). Every
 * function declared in that folder expects the dependency lock to be held,
 * unless its documentation says "Needs no lock." or names the other locks it
 * needs.
 *
 * No request to a controller driver and no sleep happens with the
 * dependency lock or a bus lock held. Nor with the DMA lock: a request that
 * turns DMA on holds it, and makes no such request.
 *
 * The dependency lock is held only for short sections. It protects the
 * list of owners and each owner's Users, the list of controller records,
 * the State, Kinds and registrations of a record, its GpioUsers and
 * CallsInFlight (controller/record.h), the bookkeeping of waiting devices,
 * and the Controller field of a consumer. The state an owner keeps for its
 * hardware, such as the slots of a clock or the output of a regulator, is
 * protected by the owner's operation lock instead. The record of one
 * consumer (consumer/consumer.h) belongs to that device: the request that
 * marked the device busy changes it, see the locking rule in
 * consumer/consumer.h.
 *
 * An owner operation runs without the dependency lock. So that the owner
 * stays registered meanwhile, the caller raises the owner's Users under the
 * dependency lock before it calls Acquire (a reservation). The reservation
 * becomes the token's user when Acquire succeeds, and is taken back under
 * the lock when it fails. After a successful Release, the caller lowers
 * Users under the lock. An owner is unregistered only while Users is zero.
 *
 * Lock order, as the code takes the locks:
 * 1. The DMA lock (core/dma.c), then the PCI critical section, then the lock
 *    of one bus, then the dependency lock. The PCI critical section is only
 *    taken by the PCI bus and around the RP1 code that the PCI bus calls. See
 *    DmDmaBeginHostStart in core/dma.h for why the DMA lock comes first.
 *    A device request holds the lock of its bus only for short sections. It
 *    holds the DMA lock only when it turns DMA on (bus mastering or the
 *    DeviceStart stage, see DmHandleIoctl). Such a request makes no controller
 *    request, but it may wait for its device to be idle and for the bus lock
 *    while it holds the DMA lock.
 *    The device registry lock comes after the bus lock too: the removal of
 *    the RP1 runtime asks DmDeviceDmaInUse with the PCI critical section and
 *    the lock of the RP1 bus held. No bus lock is taken with the registry lock
 *    held.
 * 2. A busy device (consumer/consumer.h) or the lock of one ACPI device,
 *    then the operation lock of a regulator, then the operation lock of
 *    a controller record, then the dependency lock. No bus lock is held
 *    when an operation lock is taken. An operation of one controller never
 *    calls another controller, and an operation of a regulator calls only
 *    GPIO controllers. No operation takes the locks of two regulators.
 * 3. Nothing is taken while the dependency lock is held, except the lock of
 *    the started drivers (core/drivers.c) for the driver lookup of a
 *    controller enable, and the device registry lock (g_dmDevicesLock in
 *    core/devices.c) for the driver of a device (DmDeviceGetDriver). No other
 *    lock is ever taken while one of these two is held.
 * 4. Requests to a controller driver (controller/calls.h) are made with the
 *    operation lock of that controller held, so every request has a
 *    deadline, and a controller driver must never call deviced in a way
 *    that needs the same locks while it handles one. See
 *    docs/device-controllers.md.
 */

/**
 * @brief Set up the dependency lock. Call once, before the first bus starts.
 * Needs no lock.
 */
__EXTERN void
DmDependencyInitialize(void);

/**
 * @brief Take the dependency lock. The caller may hold the lock of one bus,
 * the DMA lock and operation locks before it, and must not hold the
 * dependency lock already. Give it back before any request to a driver and
 * before any sleep.
 */
__EXTERN void
DmDependencyLock(void);

/**
 * @brief Give the dependency lock back.
 */
__EXTERN void
DmDependencyUnlock(void);

/**
 * @brief Pass on the result of a request to a controller driver as an owner
 * result. To a caller of an owner operation, OS_ENOTSUPPORTED means "this
 * owner cannot do that", and deviced uses it for a dependency without an
 * owner. A driver that fails a request with that code has failed, so it
 * becomes OS_EDEVFAULT. Every other code is passed on as it is.
 *
 * @param status Result of a DmController* or DmGpio* request.
 * @return status, with OS_ENOTSUPPORTED replaced by OS_EDEVFAULT.
 */
static inline oserr_t
DmOwnerDriverResult(
    _In_ oserr_t status)
{
    if (status == OS_ENOTSUPPORTED) {
        return OS_EDEVFAULT;
    }
    return status;
}

/**
 * @brief Hardware operations for a clock, reset, power or supply dependency.
 * Acquire returns a token only on success and undoes all changes on failure.
 * Release consumes the token only on success. Errors leave it valid for retry.
 * The callbacks handle resources shared between tokens. For example, a clock
 * must stay enabled until its last user releases it.
 * Callbacks other than Accepts run without the dependency lock and without a
 * bus lock. They may block, and they hold the owner's own operation lock
 * while they change its state or call a driver. They take the dependency
 * lock only for short sections, and must not take the lock of a bus, nor a
 * lock that calls back into a bus. The caller has reserved one user of the
 * owner before Acquire, so the owner stays registered while it runs. Context
 * and the
 * operations table must remain valid until registration ends. Firmware code
 * interprets property bytes before passing validated selectors to callbacks.
 *
 * Acquire and Release are required. Every entry after them is optional. An
 * owner that cannot do an operation leaves it NULL, and deviced answers
 * OS_ENOTSUPPORTED for it. The optional entries that take a token are called
 * only for a token that Acquire returned and Release has not consumed yet.
 */
struct DmDependencyOperations {
    /**
     * @brief Enable a dependency and create a token for this consumer.
     *
     * @param context Hardware state owned by the registered driver.
     * @param dependency Validated hardware node and resource selector.
     * @param token Receives the token on success.
     * @return OS_EOK on success, or a driver error with all changes undone.
     */
    oserr_t (*Acquire)(
        _In_  void*                               context,
        _In_  const struct FdtPlatformDependency* dependency,
        _Out_ void**                              token);

    /**
     * @brief Release one consumer's dependency token.
     *
     * @param context Hardware state owned by the registered driver.
     * @param token Token from Acquire. Remains valid if release fails.
     * @return OS_EOK when released, or a driver error that allows retry.
     */
    oserr_t (*Release)(
        _In_ void* context,
        _In_ void* token);

    /**
     * @brief Optional. Check whether this owner handles one selector of its node.
     * An owner may handle only some selectors, for example one clock of a clock
     * controller. A selector it does not handle counts as having no owner: the
     * consumer is held back from its driver, and DevicePrepare fails with
     * OS_ENOTSUPPORTED. NULL means every selector of the node is handled.
     * Called with the dependency lock held: it must not block, and must not
     * call a driver.
     *
     * @param context Hardware state owned by the registered driver.
     * @param dependency Validated hardware node and resource selector.
     * @return Nonzero when Acquire may be called for this selector.
     */
    int (*Accepts)(
        _In_ void*                               context,
        _In_ const struct FdtPlatformDependency* dependency);

    /**
     * @brief Optional. Read the current rate of an acquired clock.
     *
     * @param context Hardware state owned by the registered driver.
     * @param token Token from Acquire for an FdtPlatformClock dependency.
     * @param rate Receives the rate in Hz on success.
     * @return OS_EOK, or a driver error.
     */
    oserr_t (*ClockRate)(
        _In_  void*     context,
        _In_  void*     token,
        _Out_ uint64_t* rate);

    /**
     * @brief Optional. Make an acquired clock run at minimum Hz or faster.
     * A clock that already runs at minimum or faster is left as it is. A
     * slower clock is set to minimum. The owner never makes the clock slower,
     * and keeps no record of the request: nothing lowers the clock later.
     *
     * @param context Hardware state owned by the registered driver.
     * @param token Token from Acquire for an FdtPlatformClock dependency.
     * @param minimum Lowest acceptable rate in Hz, never zero.
     * @param rate Receives the rate in Hz the clock has afterwards, on
     *             success.
     * @return OS_EOK, or a driver error.
     */
    oserr_t (*ClockSetMinRate)(
        _In_  void*     context,
        _In_  void*     token,
        _In_  uint64_t  minimum,
        _Out_ uint64_t* rate);

    /**
     * @brief Optional. Switch an acquired supply on or off for one token.
     * Acquire only reserves a supply and leaves its state alone. DevicePrepare
     * then calls this with enable set, unless the driver runs the supply
     * itself (DeviceSupplyManage). An owner that leaves this NULL has a supply
     * that is always on. A consumer may switch it off and on again, for
     * example to power cycle an SD card. Release takes back the token's
     * switch-on and must keep the state the owner holds for its other users.
     *
     * @param context Hardware state owned by the registered driver.
     * @param token Token from Acquire for an FdtPlatformSupply dependency.
     * @param enable Nonzero to switch the supply on, zero to switch it off.
     * @return OS_EOK, OS_ENOTSUPPORTED when the supply cannot be switched
     *         off, or a driver error with the supply state unchanged.
     */
    oserr_t (*SupplySwitch)(
        _In_ void* context,
        _In_ void* token,
        _In_ int   enable);

    /**
     * @brief Optional. Read the present voltage of an acquired supply.
     *
     * @param context Hardware state owned by the registered driver.
     * @param token Token from Acquire for an FdtPlatformSupply dependency.
     * @param microvolts Receives the voltage in microvolts on success.
     * @return OS_EOK, or a driver error.
     */
    oserr_t (*SupplyVoltage)(
        _In_  void*     context,
        _In_  void*     token,
        _Out_ uint32_t* microvolts);

    /**
     * @brief Optional. Set an acquired supply to a voltage inside a range.
     * The owner picks the lowest voltage it can produce inside the range, and
     * fails if the range has no such voltage. Firmware limits such as
     * regulator-min-microvolt and regulator-max-microvolt are applied by the
     * owner.
     *
     * @param context Hardware state owned by the registered driver.
     * @param token Token from Acquire for an FdtPlatformSupply dependency.
     * @param minimum Lowest acceptable voltage in microvolts.
     * @param maximum Highest acceptable voltage in microvolts.
     * @return OS_EOK, OS_EINVALPARAMS for an empty range, OS_ENOTSUPPORTED when
     *         no voltage in the range can be produced, or a driver error.
     */
    oserr_t (*SupplySetVoltage)(
        _In_ void*    context,
        _In_ void*    token,
        _In_ uint32_t minimum,
        _In_ uint32_t maximum);
};

/**
 * @brief One registered owner: the firmware node and the kind of dependency
 * it handles, and its operations. A node and a kind have at most one owner,
 * but one node may have an owner for each kind. The HDMI dvp block of a
 * Raspberry Pi is an example: it has reset lines and clocks, and each kind
 * may be served by its own owner.
 * Users counts the tokens that Acquire returned and Release has not consumed
 * yet, and the reservations of acquires that are still running. The owner
 * must stay registered until this count reaches zero. The dependency lock
 * protects it.
 */
struct DmDependencyOwner {
    struct DmDependencyOwner*            Next;
    uint32_t                             Node;
    enum FdtPlatformDependencyKind       Kind;
    uint32_t                             Users;
    const struct DmDependencyOperations* Operations;
    void*                                Context;
};

/**
 * @brief Find the owner that handles one dependency entry. The owner is
 * looked up by the node and the kind of the entry.
 *
 * @param dependency Plan entry with node, kind and selector.
 * @return The owner, or NULL when the node has no owner of that kind or the
 *         owner's Accepts callback rejects the selector.
 */
__EXTERN struct DmDependencyOwner*
DmDependencyFindOwner(
    _In_ const struct FdtPlatformDependency* dependency);

/**
 * @brief Count the tokens of the owner of one node and one kind that are not
 * released yet, with the reservations of acquires that are still running.
 *
 * @param hostNode Registered node offset.
 * @param kind     Kind of dependency the owner was registered for.
 * @return The number of tokens not yet released, or zero when the node has no
 *         owner of that kind.
 */
__EXTERN uint32_t
DmDependencyUsers(
    _In_ uint32_t                       hostNode,
    _In_ enum FdtPlatformDependencyKind kind);

/**
 * @brief Register the owner of one kind of dependency of one hardware node.
 * An owner that serves two kinds of one node registers once for each kind,
 * with the same operations and context. Registration acquires nothing. The
 * caller has checked that hostNode is an enabled node of the firmware tree
 * and that operations has Acquire and Release set. Devices that wait for
 * this owner are not released here: the caller has its bus release them once
 * all of its registrations are done (PlatformWaitingRelease for the platform
 * bus), so no device is released on a registration that is rolled back.
 *
 * @param hostNode Firmware node offset of the dependency node. This is the
 *                 offset itself, not a phandle and not a device ID.
 * @param kind Kind of dependency this owner handles on the node. Only plan
 *             entries of this kind find the owner.
 * @param operations Operations of the owner. Must stay valid until the owner
 *                   is unregistered.
 * @param context Passed to every operation of the owner.
 * @return OS_EOK, OS_EEXISTS when the node already has an owner of that
 *         kind, or OS_EOOM.
 */
__EXTERN oserr_t
DmDependencyRegister(
    _In_ uint32_t                             hostNode,
    _In_ enum FdtPlatformDependencyKind       kind,
    _In_ const struct DmDependencyOperations* operations,
    _In_ void*                                context);

/**
 * @brief Remove the owner of one kind of a dependency node once all of its
 * tokens are released. An owner of another kind on the same node stays. The
 * caller frees the owner's context only after every registration that uses
 * it is removed.
 *
 * @param hostNode Firmware node offset the owner was registered for.
 * @param kind     Kind the owner was registered for.
 * @return OS_EOK when removed, OS_EBUSY while devices still hold tokens, or
 *         OS_ENOENT when the node has no owner of that kind.
 */
__EXTERN oserr_t
DmDependencyUnregister(
    _In_ uint32_t                       hostNode,
    _In_ enum FdtPlatformDependencyKind kind);

#endif //!__DEVICED_DEPENDENCY_OWNERS_H__
