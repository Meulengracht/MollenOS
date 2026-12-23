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
 * Supply owners for "regulator-fixed" and "regulator-gpio" nodes.
 *
 * Every regulator of the firmware tree that firmware/bindings/regulators.c
 * accepts gets a dependency owner when the platform bus starts. The owner
 * drives the regulator's GPIO lines through the internal GPIO line interface
 * (controller/gpio.h), so it only works once a driver has enabled the GPIO
 * controller behind those lines. Until then, Accepts reports the regulator
 * as not ready and devices that need it are held back.
 *
 * State kept per regulator:
 * - Users counts tokens, one per prepared device that names the regulator.
 *   The first token adds the regulator as a user of each GPIO controller it
 *   needs, and the last token removes it again.
 * - OnRequests counts tokens that asked for the supply to be on. The enable
 *   line goes off when this count drops to zero, unless the regulator is
 *   marked always on.
 * - OutputState is the state deviced believes the output has, and whether
 *   deviced has driven the enable line yet. It starts as assumed on for
 *   "regulator-boot-on", "regulator-always-on" and regulators without an
 *   enable line, and as assumed off otherwise. No line is read back or
 *   changed at registration time. The first switch sets the line's direction
 *   and level.
 * - SelectorState says whether deviced has selected a voltage on the selector
 *   line of a GPIO regulator.
 *
 * Locks: every callback but Accepts runs without the dependency lock and
 * without a bus lock, and holds the regulator's own operation lock
 * (struct DmRegulator) for the whole operation, its GPIO requests and
 * delays included. Only operations on the same regulator wait for each
 * other, so a GPIO driver that does not answer holds up only the supplies
 * it switches. The GPIO requests take the GPIO controller's operation lock
 * themselves (controller/gpio.h), and the GPIO user counts are changed in
 * short sections under the dependency lock. Accepts is called by
 * DmDependencyFindOwner with the dependency lock held. The bundled trees ask
 * for delays of at most 5 ms.
 *
 * Error codes: OS_ENOTSUPPORTED from a switch-off, a voltage read or a
 * voltage selection means only what docs/device-supplies.md says. The
 * regulator is always on or has no enable line, or the firmware description
 * does not offer that operation or voltage. Only this file decides that, from
 * the description. A failed GPIO request underneath is a failure whatever its
 * code, so DmOwnerDriverResult turns OS_ENOTSUPPORTED from the GPIO
 * layer into OS_EDEVFAULT. Every other code is passed on as it is.
 */

#include <ddk/utils.h>
#include <firmware/bindings/regulators.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <stdlib.h>
#include <time.h>

#include <dependency/controller/gpio.h>
#include <dependency/owners.h>

#include <dependency/owners/regulator.h>
#include <time-point.h>

/**
 * @brief What deviced believes about the output of a regulator, and whether
 * it has driven the enable line. The direction of the line is set by the
 * first switch, so an assumed state means the line was never touched.
 */
enum DmRegulatorOutput {
    // Believed off from the firmware description. The line was never driven.
    DmRegulatorOutputAssumedOff,
    // Believed on: "regulator-boot-on", "regulator-always-on" or no enable
    // line at all. The line was never driven.
    DmRegulatorOutputAssumedOn,
    // deviced set the line's direction and drove it to the off level.
    DmRegulatorOutputDrivenOff,
    // deviced set the line's direction and drove it to the on level.
    DmRegulatorOutputDrivenOn
};

/**
 * @brief Whether deviced has selected the voltage of a GPIO regulator.
 */
enum DmRegulatorSelector {
    // The selector line was never driven. Its level decides the voltage.
    DmRegulatorSelectorUntouched,
    // deviced set the line's direction and level. Microvolts is the voltage.
    DmRegulatorSelectorDriven
};

/**
 * @brief What deviced knows about when the enable line last went off. The
 * "off-on-delay-us" property asks for a minimum time between that moment and
 * the next switch-on.
 */
enum DmRegulatorOffTime {
    // deviced has not driven the line off, so no delay applies.
    DmRegulatorOffTimeNone,
    // OffAt holds the time the line went off. The delay counts from there.
    DmRegulatorOffTimeKnown,
    // The line went off, but the clock could not be read at that moment.
    // The next switch-on waits the whole delay.
    DmRegulatorOffTimeUnknown
};

/**
 * @brief Owner state of one regulator. See the file description.
 * Microvolts is valid while SelectorState is DmRegulatorSelectorDriven.
 * OffAt is valid while OffTime is DmRegulatorOffTimeKnown.
 * OperationLock protects everything from Users down. The dependency lock
 * protects Next. Node, Name and Description never change.
 */
struct DmRegulator {
    struct DmRegulator*      Next;
    struct usched_mtx              OperationLock;
    uint32_t                       Node;
    const char*                    Name;
    struct FdtRegulator            Description;
    uint32_t                       Users;
    uint32_t                       OnRequests;
    enum DmRegulatorOutput   OutputState;
    enum DmRegulatorSelector SelectorState;
    uint32_t                       Microvolts;
    enum DmRegulatorOffTime  OffTime;
    struct timespec                OffAt;
};

/**
 * @brief One device's token for a regulator. On is set while this device asks
 * for the supply to be on.
 */
struct DmRegulatorToken {
    struct DmRegulator* Regulator;
    int                       On;
};

static oserr_t
__RegulatorWaitUntil(
    _In_ struct DmRegulator* regulator,
    _In_ const struct timespec*    deadline)
{
    struct timespec now;

    // usched_job_sleep takes a time on the monotonic clock, as in controller/calls.c.
    if (timespec_get(&now, TIME_MONOTONIC) != TIME_MONOTONIC) {
        ERROR("__RegulatorWaitUntil: regulator %s could not read the clock", regulator->Name);
        return OS_EUNKNOWN;
    }

    if (!DmTimeBefore(&now, deadline)) {
        return OS_EOK;
    }

    if (usched_job_sleep(deadline) != 0) {
        ERROR("__RegulatorWaitUntil: regulator %s could not sleep", regulator->Name);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static oserr_t
__RegulatorWaitUs(
    _In_ struct DmRegulator* regulator,
    _In_ uint32_t                  microseconds)
{
    struct timespec deadline;

    if (microseconds == 0) {
        return OS_EOK;
    }

    if (DmTimeFromNow(microseconds, &deadline) != TIME_MONOTONIC) {
        ERROR("__RegulatorWaitUs: regulator %s could not read the clock", regulator->Name);
        return OS_EUNKNOWN;
    }
    return __RegulatorWaitUntil(regulator, &deadline);
}

static oserr_t
__RegulatorDriveLine(
    _In_ struct DmRegulator*      regulator,
    _In_ const struct FdtRegulatorLine* line,
    _In_ int                            directionSet,
    _In_ uint32_t                       value)
{
    oserr_t status;

    // The first use sets the direction together with the level. Later uses
    // only change the level. The caller records the new state on success.
    if (!directionSet) {
        status = DmGpioSetDirection(
            line->Line.Controller,
            line->Line.Line,
            DM_GPIO_OUTPUT,
            value
        );
        if (status != OS_EOK) {
            return DmOwnerDriverResult(status);
        }
        return OS_EOK;
    }

    status = DmGpioSetValue(line->Line.Controller, line->Line.Line, value);
    if (status != OS_EOK) {
        return DmOwnerDriverResult(status);
    }
    return OS_EOK;
}

static int
__RegulatorOutputIsOn(
    _In_ const struct DmRegulator* regulator)
{
    return regulator->OutputState == DmRegulatorOutputAssumedOn ||
           regulator->OutputState == DmRegulatorOutputDrivenOn;
}

static int
__RegulatorOutputIsDriven(
    _In_ const struct DmRegulator* regulator)
{
    return regulator->OutputState == DmRegulatorOutputDrivenOff ||
           regulator->OutputState == DmRegulatorOutputDrivenOn;
}

// Waits out what is left of the minimum off time ("off-on-delay-us") before
// the output may come back.
static oserr_t
__RegulatorWaitOffOnDelay(
    _In_ struct DmRegulator* regulator)
{
    struct timespec ready;

    switch (regulator->OffTime) {
        case DmRegulatorOffTimeNone:
            return OS_EOK;
        case DmRegulatorOffTimeUnknown:
            // Any part of the delay may have passed. Wait all of it.
            return __RegulatorWaitUs(regulator, regulator->Description.OffOnDelayUs);
        case DmRegulatorOffTimeKnown:
            ready = regulator->OffAt;
            DmTimeAddUs(&ready, regulator->Description.OffOnDelayUs);
            return __RegulatorWaitUntil(regulator, &ready);
    }
    return OS_EOK;
}

static oserr_t
__RegulatorSetOutput(
    _In_ struct DmRegulator* regulator,
    _In_ int                       on)
{
    const struct FdtRegulator* description = &regulator->Description;
    int                        wasOn = __RegulatorOutputIsOn(regulator);
    oserr_t                    status;
    oserr_t                    rollback;

    if (on && description->OffOnDelayUs != 0) {
        status = __RegulatorWaitOffOnDelay(regulator);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __RegulatorDriveLine(
        regulator,
        &description->Enable,
        __RegulatorOutputIsDriven(regulator),
        (on ? 1U : 0U) ^ (uint32_t)description->Enable.ActiveLow
    );
    if (status != OS_EOK) {
        ERROR("__RegulatorSetOutput: regulator %s could not be switched %s (%u)",
              regulator->Name, on ? "on" : "off", status);
        return status;
    }

    if (!on) {
        // The line is off, so the switch has succeeded whatever the clock
        // says. An error here would leave the caller's on-request counted
        // for an output that is off.
        regulator->OutputState = DmRegulatorOutputDrivenOff;
        if (timespec_get(&regulator->OffAt, TIME_MONOTONIC) != TIME_MONOTONIC) {
            WARNING("__RegulatorSetOutput: regulator %s went off at an unknown time, the clock could not be read",
                    regulator->Name);
            regulator->OffTime = DmRegulatorOffTimeUnknown;
            return OS_EOK;
        }
        regulator->OffTime = DmRegulatorOffTimeKnown;
        return OS_EOK;
    }

    // A regulator that was already on, for example after "regulator-boot-on",
    // needs no start-up time. One that just came up gets it before any user
    // relies on the output.
    regulator->OutputState = DmRegulatorOutputDrivenOn;
    if (wasOn) {
        return OS_EOK;
    }

    status = __RegulatorWaitUs(regulator, description->StartupDelayUs);
    if (status != OS_EOK) {
        // The caller counts no request after an error. Switch the output off
        // again, so it matches that count and the next switch-on waits the
        // whole start-up time. Only this call turned it on, so no other user
        // loses the supply.
        rollback = __RegulatorSetOutput(regulator, 0);
        if (rollback != OS_EOK) {
            ERROR("__RegulatorSetOutput: regulator %s stays on after its start-up wait failed (%u)",
                  regulator->Name, rollback);
        }
        return status;
    }
    return OS_EOK;
}

static int
__RegulatorCanSwitchOff(
    _In_ const struct DmRegulator* regulator)
{
    return regulator->Description.Enable.Present && !regulator->Description.AlwaysOn;
}

static int
__RegulatorAccepts(
    _In_ void*                               context,
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct DmRegulator* regulator = context;

    // The supply works only once requests for its lines reach a driver. So a
    // waiting device is released exactly when its regulators can work.
    if (dependency->Kind != FdtPlatformSupply) {
        return 0;
    }

    if (regulator->Description.Enable.Present &&
        !DmGpioIsReady(regulator->Description.Enable.Line.Controller)) {
        return 0;
    }

    if (regulator->Description.Selector.Present &&
        !DmGpioIsReady(regulator->Description.Selector.Line.Controller)) {
        return 0;
    }
    return 1;
}

static void
__RegulatorRemoveGpioUsers(
    _In_ struct DmRegulator* regulator)
{
    if (regulator->Description.Enable.Present) {
        DmGpioRemoveUser(regulator->Description.Enable.Line.Controller);
    }
    if (regulator->Description.Selector.Present) {
        DmGpioRemoveUser(regulator->Description.Selector.Line.Controller);
    }
}

static oserr_t
__RegulatorAddGpioUsers(
    _In_ struct DmRegulator* regulator)
{
    oserr_t status;

    if (regulator->Description.Enable.Present) {
        status = DmGpioAddUser(regulator->Description.Enable.Line.Controller);
        if (status != OS_EOK) {
            ERROR("__RegulatorAddGpioUsers: regulator %s enable line controller is unavailable (%u)",
                  regulator->Name, status);
            return status;
        }
    }

    if (regulator->Description.Selector.Present) {
        status = DmGpioAddUser(regulator->Description.Selector.Line.Controller);
        if (status != OS_EOK) {
            ERROR("__RegulatorAddGpioUsers: regulator %s selector line controller is unavailable (%u)",
                  regulator->Name, status);
            if (regulator->Description.Enable.Present) {
                DmGpioRemoveUser(regulator->Description.Enable.Line.Controller);
            }
            return status;
        }
    }
    return OS_EOK;
}

// The acquire of a regulator. Needs the regulator's operation lock, see
// __RegulatorAcquire.
static oserr_t
__RegulatorAcquireLocked(
    _In_  struct DmRegulator*                 regulator,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmRegulatorToken* regulatorToken;
    int                      accepted;
    oserr_t                  status;

    DmDependencyLock();
    accepted = __RegulatorAccepts(regulator, dependency);
    DmDependencyUnlock();
    if (!accepted) {
        ERROR("__RegulatorAcquire: regulator %s cannot be used yet", regulator->Name);
        return OS_ENOTSUPPORTED;
    }

    if (regulator->Users == UINT32_MAX) {
        ERROR("__RegulatorAcquire: regulator %s has too many users", regulator->Name);
        return OS_EOVERFLOW;
    }

    regulatorToken = calloc(1, sizeof(struct DmRegulatorToken));
    if (regulatorToken == NULL) {
        ERROR("__RegulatorAcquire: regulator %s could not allocate a token (%u)", regulator->Name, OS_EOOM);
        return OS_EOOM;
    }

    // The first user keeps the GPIO controllers enabled for every later one.
    if (regulator->Users == 0) {
        DmDependencyLock();
        status = __RegulatorAddGpioUsers(regulator);
        DmDependencyUnlock();
        if (status != OS_EOK) {
            free(regulatorToken);
            return status;
        }
    }

    // Reserving changes nothing. deviced asks for the supply to be switched
    // on afterwards, unless the driver runs it itself.
    regulatorToken->Regulator = regulator;
    regulator->Users++;
    *token = regulatorToken;
    return OS_EOK;
}

static oserr_t
__RegulatorAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmRegulator* regulator = context;
    oserr_t             status;

    usched_mtx_lock(&regulator->OperationLock);
    status = __RegulatorAcquireLocked(regulator, dependency, token);
    usched_mtx_unlock(&regulator->OperationLock);
    return status;
}

// Takes back a token's request for the supply to be on, if it has one.
static void
__RegulatorDropOnRequest(
    _In_ struct DmRegulator*      regulator,
    _In_ struct DmRegulatorToken* regulatorToken)
{
    if (!regulatorToken->On) {
        return;
    }
    regulatorToken->On = 0;
    regulator->OnRequests--;
}

// The release of a regulator token. Needs the regulator's operation lock, see
// __RegulatorRelease.
static oserr_t
__RegulatorReleaseLocked(
    _In_ struct DmRegulator*      regulator,
    _In_ struct DmRegulatorToken* regulatorToken)
{
    int     ready;
    oserr_t status;

    // The last device that asked for the supply takes its request back. Its
    // output goes off unless the regulator must stay on.
    if (regulatorToken->On && regulator->OnRequests == 1 && __RegulatorCanSwitchOff(regulator)) {
        status = __RegulatorSetOutput(regulator, 0);
        if (status != OS_EOK) {
            // A gone GPIO controller can no longer switch anything. Finish the
            // release so the device can stop. Other errors keep the token.
            DmDependencyLock();
            ready = DmGpioIsReady(regulator->Description.Enable.Line.Controller);
            DmDependencyUnlock();
            if (ready) {
                return status;
            }
            WARNING("__RegulatorRelease: regulator %s is released without switching it off", regulator->Name);
        }
    }

    __RegulatorDropOnRequest(regulator, regulatorToken);

    regulator->Users--;
    if (regulator->Users == 0) {
        DmDependencyLock();
        __RegulatorRemoveGpioUsers(regulator);
        DmDependencyUnlock();
    }
    free(regulatorToken);
    return OS_EOK;
}

static oserr_t
__RegulatorRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct DmRegulator* regulator = context;
    oserr_t             status;

    usched_mtx_lock(&regulator->OperationLock);
    status = __RegulatorReleaseLocked(regulator, token);
    usched_mtx_unlock(&regulator->OperationLock);
    return status;
}

static oserr_t
__RegulatorSwitchOn(
    _In_ struct DmRegulator*      regulator,
    _In_ struct DmRegulatorToken* regulatorToken)
{
    oserr_t status;

    if (regulatorToken->On) {
        return OS_EOK;
    }

    if (regulator->OnRequests == UINT32_MAX) {
        ERROR("__RegulatorSwitchOn: regulator %s has too many on requests", regulator->Name);
        return OS_EOVERFLOW;
    }

    // Drive the line when the output is off, or when its direction was
    // never set. A boot-on regulator is believed on, but its line is
    // still unconfigured until the first switch.
    if (regulator->Description.Enable.Present &&
        regulator->OutputState != DmRegulatorOutputDrivenOn) {
        status = __RegulatorSetOutput(regulator, 1);
        if (status != OS_EOK) {
            return status;
        }
    }
    regulatorToken->On = 1;
    regulator->OnRequests++;
    return OS_EOK;
}

static oserr_t
__RegulatorSwitchOff(
    _In_ struct DmRegulator*      regulator,
    _In_ struct DmRegulatorToken* regulatorToken)
{
    oserr_t status;

    // A regulator without an enable line, or one marked always on, cannot be
    // switched off. Say so, instead of letting a driver believe a card lost
    // power during a power cycle.
    if (!__RegulatorCanSwitchOff(regulator)) {
        TRACE("__RegulatorSwitchOff: regulator %s cannot be switched off", regulator->Name);
        return OS_ENOTSUPPORTED;
    }

    // Another device still needs the supply. Only this device's request goes.
    if (regulator->OnRequests > (regulatorToken->On ? 1U : 0U)) {
        __RegulatorDropOnRequest(regulator, regulatorToken);
        return OS_EOK;
    }

    // The same rule as for switching on: skip only a line that deviced has
    // already driven to the off level.
    if (regulator->OutputState != DmRegulatorOutputDrivenOff) {
        status = __RegulatorSetOutput(regulator, 0);
        if (status != OS_EOK) {
            return status;
        }
    }

    __RegulatorDropOnRequest(regulator, regulatorToken);
    return OS_EOK;
}

static oserr_t
__RegulatorSwitch(
    _In_ void* context,
    _In_ void* token,
    _In_ int   enable)
{
    struct DmRegulator* regulator = context;
    oserr_t             status;

    usched_mtx_lock(&regulator->OperationLock);
    if (enable) {
        status = __RegulatorSwitchOn(regulator, token);
    } else {
        status = __RegulatorSwitchOff(regulator, token);
    }
    usched_mtx_unlock(&regulator->OperationLock);
    return status;
}

// The voltage read. Needs the regulator's operation lock, see __RegulatorVoltage.
static oserr_t
__RegulatorVoltageLocked(
    _In_  struct DmRegulator* regulator,
    _In_  void*               token,
    _Out_ uint32_t*           microvolts)
{
    const struct FdtRegulator* description = &regulator->Description;
    uint32_t                   level;
    uint32_t                   value;
    oserr_t                    status;

    _CRT_UNUSED(token);

    if (description->Type == FdtRegulatorFixed) {
        if (description->MinimumMicrovolts == 0) {
            return OS_ENOTSUPPORTED;
        }
        *microvolts = description->MinimumMicrovolts;
        return OS_EOK;
    }

    if (regulator->SelectorState == DmRegulatorSelectorDriven) {
        *microvolts = regulator->Microvolts;
        return OS_EOK;
    }

    // Nothing selected a voltage yet. Read the selector line and look its
    // logical value up in the states table.
    status = DmGpioGetValue(
        description->Selector.Line.Controller,
        description->Selector.Line.Line,
        &level
    );
    if (status != OS_EOK) {
        ERROR("__RegulatorVoltage: regulator %s selector line could not be read (GPIO %u, returned %u)",
              regulator->Name, status, DmOwnerDriverResult(status));
        return DmOwnerDriverResult(status);
    }

    value = level ^ (uint32_t)description->Selector.ActiveLow;
    for (uint32_t i = 0; i < description->StateCount; i++) {
        if (description->States[i].Value == value) {
            *microvolts = description->States[i].Microvolts;
            return OS_EOK;
        }
    }

    ERROR("__RegulatorVoltage: regulator %s selector value %u is not in its states table", regulator->Name, value);
    return OS_EPROTOCOL;
}

static oserr_t
__RegulatorVoltage(
    _In_  void*     context,
    _In_  void*     token,
    _Out_ uint32_t* microvolts)
{
    struct DmRegulator* regulator = context;
    oserr_t             status;

    usched_mtx_lock(&regulator->OperationLock);
    status = __RegulatorVoltageLocked(regulator, token, microvolts);
    usched_mtx_unlock(&regulator->OperationLock);
    return status;
}

// The voltage selection. Needs the regulator's operation lock, see
// __RegulatorSetVoltage.
static oserr_t
__RegulatorSetVoltageLocked(
    _In_ struct DmRegulator* regulator,
    _In_ void*               token,
    _In_ uint32_t            minimum,
    _In_ uint32_t            maximum)
{
    const struct FdtRegulator*      description = &regulator->Description;
    const struct FdtRegulatorState* chosen = NULL;
    oserr_t                         status;

    _CRT_UNUSED(token);

    if (minimum > maximum) {
        return OS_EINVALPARAMS;
    }

    if (description->Type == FdtRegulatorFixed) {
        if (description->MinimumMicrovolts == 0 ||
            description->MinimumMicrovolts < minimum || description->MinimumMicrovolts > maximum) {
            return OS_ENOTSUPPORTED;
        }
        return OS_EOK;
    }

    // Pick the lowest listed voltage inside the range. The decoder has
    // already checked every state against the regulator's own limits.
    for (uint32_t i = 0; i < description->StateCount; i++) {
        const struct FdtRegulatorState* state = &description->States[i];

        if (state->Microvolts < minimum || state->Microvolts > maximum) {
            continue;
        }
        if (chosen == NULL || state->Microvolts < chosen->Microvolts) {
            chosen = state;
        }
    }

    if (chosen == NULL) {
        TRACE("__RegulatorSetVoltage: regulator %s has no state between %u and %u", regulator->Name, minimum, maximum);
        return OS_ENOTSUPPORTED;
    }

    if (regulator->SelectorState == DmRegulatorSelectorDriven &&
        regulator->Microvolts == chosen->Microvolts) {
        return OS_EOK;
    }

    status = __RegulatorDriveLine(
        regulator,
        &description->Selector,
        regulator->SelectorState == DmRegulatorSelectorDriven,
        chosen->Value ^ (uint32_t)description->Selector.ActiveLow
    );
    if (status != OS_EOK) {
        ERROR("__RegulatorSetVoltage: regulator %s could not select %u uV (%u)",
              regulator->Name, chosen->Microvolts, status);
        return status;
    }

    regulator->SelectorState = DmRegulatorSelectorDriven;
    regulator->Microvolts = chosen->Microvolts;
    return __RegulatorWaitUs(regulator, description->SettlingTimeUs);
}

static oserr_t
__RegulatorSetVoltage(
    _In_ void*    context,
    _In_ void*    token,
    _In_ uint32_t minimum,
    _In_ uint32_t maximum)
{
    struct DmRegulator* regulator = context;
    oserr_t             status;

    usched_mtx_lock(&regulator->OperationLock);
    status = __RegulatorSetVoltageLocked(regulator, token, minimum, maximum);
    usched_mtx_unlock(&regulator->OperationLock);
    return status;
}

static const struct DmDependencyOperations g_regulatorOperations = {
    .Acquire = __RegulatorAcquire,
    .Release = __RegulatorRelease,
    .Accepts = __RegulatorAccepts,
    .SupplySwitch = __RegulatorSwitch,
    .SupplyVoltage = __RegulatorVoltage,
    .SupplySetVoltage = __RegulatorSetVoltage
};

// Every list that DmRegulatorsRegister set up and DmRegulatorsRemove has not
// emptied, for DmRegulatorDrivesLine. The dependency lock protects it.
static struct DmRegulatorList* g_regulatorLists;

/**
 * @brief State of the regulator registration walk. Status holds the first
 * error that must stop bus creation, which is only an allocation failure.
 */
struct __RegulatorWalk {
    struct FdtTree*         Tree;
    struct DmRegulatorList* List;
    oserr_t                 Status;
};

static void
__RegulatorVisit(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __RegulatorWalk*    walk = context;
    const struct FdtResources* node = &nodes[depth];
    struct DmRegulator*  regulator;
    struct FdtRegulator        description;
    oserr_t                    status;

    if (walk->Status != OS_EOK || node->Disabled || node->ParentDisabled || !FdtRegulatorIsKnown(node)) {
        return;
    }

    // An unsupported regulator gets no owner. Devices that need it keep
    // waiting, which is safer than switching half of what firmware describes.
    status = FdtRegulatorDescribe(walk->Tree, node->NodeOffset, &description);
    if (status != OS_EOK) {
        WARNING("Platform: regulator %s is not supported and gets no owner (%u)", node->Name, status);
        return;
    }

    regulator = calloc(1, sizeof(struct DmRegulator));
    if (regulator == NULL) {
        ERROR("__RegulatorVisit: regulator %s could not be allocated (%u)", node->Name, OS_EOOM);
        walk->Status = OS_EOOM;
        return;
    }

    usched_mtx_init(&regulator->OperationLock, USCHED_MUTEX_PLAIN);
    regulator->Node = node->NodeOffset;
    regulator->Name = node->Name;
    regulator->Description = description;
    regulator->OutputState = DmRegulatorOutputAssumedOff;
    if (description.AlwaysOn || description.BootOn || !description.Enable.Present) {
        regulator->OutputState = DmRegulatorOutputAssumedOn;
    }

    DmDependencyLock();
    status = DmDependencyRegister(node->NodeOffset, FdtPlatformSupply, &g_regulatorOperations, regulator);
    if (status == OS_EOK) {
        regulator->Next = walk->List->Head;
        walk->List->Head = regulator;
    }
    DmDependencyUnlock();

    if (status != OS_EOK) {
        ERROR("__RegulatorVisit: regulator %s could not be registered (%u)", node->Name, status);
        free(regulator);
        if (status == OS_EOOM) {
            walk->Status = status;
        }
        return;
    }
    TRACE("__RegulatorVisit: regulator %s registered", node->Name);
}

oserr_t
DmRegulatorsRegister(
    _In_    struct FdtTree*         tree,
    _InOut_ struct DmRegulatorList* list)
{
    struct __RegulatorWalk walk = { .Tree = tree, .List = list, .Status = OS_EOK };
    oserr_t                status;

    // The list is linked before its regulators register, so a line is known
    // as a regulator's from the moment the regulator has an owner.
    DmDependencyLock();
    list->Next = g_regulatorLists;
    g_regulatorLists = list;
    DmDependencyUnlock();

    status = FdtWalkResources(tree, __RegulatorVisit, &walk);
    if (status != OS_EOK) {
        ERROR("DmRegulatorsRegister: tree walk failed (%u)", status);
        return status;
    }
    return walk.Status;
}

oserr_t
DmRegulatorsRemove(
    _InOut_ struct DmRegulatorList* list)
{
    struct DmRegulator* regulator;
    oserr_t             status;

    // Check every regulator first, so a busy one leaves all of them in place.
    // The owner's count is the one to ask: it includes the reservations of
    // acquires that are still out, and the dependency lock protects it.
    for (regulator = list->Head; regulator != NULL; regulator = regulator->Next) {
        uint32_t users = DmDependencyUsers(regulator->Node, FdtPlatformSupply);

        if (users != 0) {
            TRACE("DmRegulatorsRemove: regulator %s still has %u users", regulator->Name, users);
            return OS_EBUSY;
        }
    }

    while (list->Head != NULL) {
        regulator = list->Head;
        status = DmDependencyUnregister(regulator->Node, FdtPlatformSupply);
        if (status != OS_EOK) {
            ERROR("DmRegulatorsRemove: regulator %s could not be unregistered (%u)",
                  regulator->Name, status);
            return status;
        }
        list->Head = regulator->Next;
        free(regulator);
    }

    // The list is empty now, and its owner may free it.
    for (struct DmRegulatorList** link = &g_regulatorLists; *link != NULL; link = &(*link)->Next) {
        if (*link == list) {
            *link = list->Next;
            break;
        }
    }
    return OS_EOK;
}

// Tells whether one line of a regulator is the given controller line.
static int
__RegulatorLineIs(
    _In_ const struct FdtRegulatorLine* regulatorLine,
    _In_ uint32_t                       controller,
    _In_ uint32_t                       line)
{
    return regulatorLine->Present && regulatorLine->Line.Controller == controller &&
           regulatorLine->Line.Line == line;
}

int
DmRegulatorDrivesLine(
    _In_ uint32_t controller,
    _In_ uint32_t line)
{
    struct DmRegulatorList* list;
    struct DmRegulator*     regulator;

    for (list = g_regulatorLists; list != NULL; list = list->Next) {
        for (regulator = list->Head; regulator != NULL; regulator = regulator->Next) {
            if (__RegulatorLineIs(&regulator->Description.Enable, controller, line) ||
                __RegulatorLineIs(&regulator->Description.Selector, controller, line)) {
                return 1;
            }
        }
    }
    return 0;
}
