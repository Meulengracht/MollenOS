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
 *   not released yet.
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
 * unless its documentation says "Needs no lock." or "Needs only the lock of
 * the consumer's bus."
 *
 * The lock protects what devices share: the registered owners and their user
 * counts, the controller records with their clocks and GPIO users, and the
 * state an owner keeps for its hardware. The record of one consumer
 * (consumer/consumer.h) belongs to that device, and the lock of its bus
 * protects it.
 *
 * Lock order, as the code takes the locks:
 * 1. The DMA lock (core/dma.c), then the lock of one bus, then the
 *    dependency lock.
 * 2. Nothing that holds the dependency lock takes the lock of a bus.
 * 3. The driver list lock (core/drivers.c) is never taken while the
 *    dependency lock is held.
 * 4. Requests to a controller driver (controller/calls.h) are made with the
 *    dependency lock held, so every request has a deadline and a controller
 *    driver must never call deviced while it handles one. See
 *    docs/device-controllers.md.
 */

/**
 * @brief Set up the dependency lock. Call once, before the first bus starts.
 * Needs no lock.
 */
__EXTERN void
DmDependencyInitialize(void);

/**
 * @brief Take the dependency lock. The caller may hold the DMA lock and the
 * lock of one bus, and must not hold the dependency lock already.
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
 * Callbacks run under the dependency lock. They may block, and they may call
 * the functions that expect that lock, such as DmGpio* in controller/gpio.h.
 * They must not take the lock of a bus, nor a lock that calls back into a
 * bus. Context and the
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
 * yet. The owner must stay registered until this count reaches zero.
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
 * released yet.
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
