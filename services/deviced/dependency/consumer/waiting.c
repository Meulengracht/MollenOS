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
 * Decides whether a device must wait for a dependency owner before it is
 * given to a driver.
 *
 * A driver cannot finish DevicePrepare while a clock, supply or other
 * dependency has no owner. Handing it the device anyway only produces a failed
 * prepare and a driver that gives up. So the bus of the device keeps it
 * published but does not match it with a driver, and asks again when an owner
 * registers. The platform bus does that in bus/platform/lifecycle/waiting.c.
 *
 * Most waiting devices have no driver at all, for example the audio codec on
 * the Raspberry Pi 4. Their detail is only traced, unless the caller asks
 * for a NOTICE line.
 */

#include <ddk/utils.h>
#include <stdio.h>

#include <dependency/consumer/consumer.h>
#include <dependency/owners.h>

static const char*
__KindName(
    _In_ enum FdtPlatformDependencyKind kind)
{
    switch (kind) {
        case FdtPlatformPower:  return "power domain";
        case FdtPlatformSupply: return "supply";
        case FdtPlatformClock:  return "clock";
        case FdtPlatformReset:  return "reset";
        case FdtPlatformPins:   return "pin state";
        case FdtPlatformPhy:    return "phy";
    }
    return "dependency";
}

static void
__WaitingLog(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ uint32_t                     first,
    _In_ uint32_t                     missing,
    _In_ enum DmWaitingLog            log)
{
    const struct FdtPlatformDependency* dependency = &consumer->Plan[first];
    const struct FdtResources*          node = FdtTreeNode(consumer->Tree, dependency->NodeOffset);
    const struct FdtResources*          state;
    char                                what[96];

    if (dependency->Kind == FdtPlatformPins) {
        // The argument of a pin entry is the state node, so name that node.
        state = FdtTreeNode(consumer->Tree, dependency->Arguments[0]);
        snprintf(what, sizeof(what), "pin state %s of %s",
                 state != NULL ? state->Name : "?", node != NULL ? node->Name : "?");
    } else if (dependency->ArgumentCount != 0) {
        snprintf(what, sizeof(what), "%s %s %u",
                 __KindName(dependency->Kind), node != NULL ? node->Name : "?", dependency->Arguments[0]);
    } else {
        snprintf(what, sizeof(what), "%s %s",
                 __KindName(dependency->Kind), node != NULL ? node->Name : "?");
    }

    // Most waiting devices have no driver at all, so their detail is only
    // traced. A device that a known driver matches is worth an operator's
    // attention, and the caller asks for that line at NOTICE level.
    if (log == DmWaitingLogNotice) {
        NOTICE("Platform: %s waits for %s before its driver can start (%u of %u dependencies have no owner)",
               consumer->Name, what, missing, consumer->PlanCount);
    } else {
        TRACE("Platform: %s waits for %s before its driver can start (%u of %u dependencies have no owner)",
              consumer->Name, what, missing, consumer->PlanCount);
    }
}

int
DmConsumerWaitingCheck(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ enum DmWaitingLog            log)
{
    uint32_t missing = 0;
    uint32_t first = 0;

    // A device whose plan did not decode does not wait. It is given to its
    // driver, and DevicePrepare reports the decoding error. This check only
    // decides, so it logs nothing about the plan.
    if (consumer->PlanStatus != OS_EOK) {
        return 0;
    }

    for (uint32_t i = 0; i < consumer->PlanCount; i++) {
        if (consumer->Plan[i].Fixed) {
            continue;
        }
        if (DmDependencyFindOwner(&consumer->Plan[i]) != NULL) {
            continue;
        }
        if (missing == 0) {
            first = i;
        }
        missing++;
    }

    if (missing != 0 && log != DmWaitingLogNone) {
        __WaitingLog(consumer, first, missing, log);
    }
    return missing != 0;
}
