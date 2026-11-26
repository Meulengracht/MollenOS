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
 * Dependency owners of the platform bus.
 *
 * Terms used across the platform bus:
 * - Dependency: something a device needs before its driver can use it, such
 *   as a clock, a supply or a reset line. The firmware decoder lists them in
 *   the device's dependency plan (firmware/bindings/dependencies.h).
 * - Owner: the code that switches the dependencies of one firmware node. It
 *   registers a table of operations for that node.
 * - Token: what an owner's Acquire returns for one device's use of one
 *   dependency. Release takes it back.
 * - Users: the number of tokens of an owner, a clock or a regulator that are
 *   not released yet.
 * - Prepared: the state of a device after DevicePrepare acquired every
 *   dependency of its plan. The device keeps its tokens until DeviceStop.
 * - Waiting: a device that is not given to a driver yet, because one of its
 *   dependencies has no owner.
 */

#ifndef __DEVICED_PLATFORM_OWNERS_DEPENDENCY_H__
#define __DEVICED_PLATFORM_OWNERS_DEPENDENCY_H__

#include <firmware/bindings/dependencies.h>

struct PlatformBus;

/**
 * @brief Pass on the result of a request to a controller driver as an owner
 * result. To a caller of an owner operation, OS_ENOTSUPPORTED means "this
 * owner cannot do that", and deviced uses it for a dependency without an
 * owner. A driver that fails a request with that code has failed, so it
 * becomes OS_EDEVFAULT. Every other code is passed on as it is.
 *
 * @param status Result of a PlatformController* or PlatformGpio* request.
 * @return status, with OS_ENOTSUPPORTED replaced by OS_EDEVFAULT.
 */
static inline oserr_t
PlatformOwnerDriverResult(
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
 * Callbacks run under the platform bus lock. They may block, and they may call
 * the platform functions that expect that lock, such as PlatformGpio* in
 * controller/gpio.h. They must not call a function that takes the bus lock
 * itself, nor take a lock that calls back into the bus. Context and the
 * operations table must remain valid until registration ends. Firmware code
 * interprets property bytes before passing validated selectors to callbacks.
 *
 * Acquire and Release are required. Every entry after them is optional. An
 * owner that cannot do an operation leaves it NULL, and deviced answers
 * OS_ENOTSUPPORTED for it. The optional entries that take a token are called
 * only for a token that Acquire returned and Release has not consumed yet.
 */
struct PlatformDependencyOperations {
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
 * @brief Register the runtime owner of one hardware dependency node.
 * Takes Bus->Lock itself.
 * Registration does not acquire resources. Devices that were held back only
 * because this node had no owner are handed to their drivers afterwards, from
 * a separate job. A failed DevicePrepare can be retried after the required
 * driver has registered.

 * @param bus Native bus whose firmware tree contains hostNode.
 * @param hostNode Exact firmware node offset, not a phandle or device ID.
 * @param operations Table with Acquire and Release populated. Must remain valid until unregister.
 * @param context Hardware state owned by the registered driver.
 * @return OS_EOK, OS_EEXISTS for a duplicate owner, or validation/removal error.
 */
__EXTERN oserr_t
PlatformDependencyRegister(
    _In_ struct PlatformBus*                        bus,
    _In_ uint32_t                                   hostNode,
    _In_ const struct PlatformDependencyOperations* operations,
    _In_ void*                                      context);

/**
 * @brief Remove a dependency owner only after all of its tokens are released.
 * Takes Bus->Lock itself.
 * Callers must serialize this operation with final bus destruction. Free the
 * hardware context only after successful removal.
 *
 * @param bus Native bus containing the registered node.
 * @param hostNode Registered node offset.
 * @return OS_EOK when removed, OS_EBUSY while consumers hold tokens, or OS_ENOENT
 *         if no owner is registered.
 */
__EXTERN oserr_t
PlatformDependencyUnregister(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode);

#endif //!__DEVICED_PLATFORM_OWNERS_DEPENDENCY_H__
