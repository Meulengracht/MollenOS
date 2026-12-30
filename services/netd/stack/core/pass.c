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
 *
 * The pass of the stack worker. A pass is made of the kinds of work listed in
 * enum __Work. Each kind is a work source (see util/scheduler.h): a function
 * that tells if an item is ready, one that processes exactly one item and, for
 * work that becomes ready at a known time, one that gives that time. The part
 * of the stack that a kind of work belongs to fills in its source. This file
 * decides the order of the sources, how many items of each one a pass may run,
 * and which source ends a pass when it comes due. It also runs the pass, ends
 * it with the OnPassEnd function of the modules, and keeps its latency
 * counters.
 */

#include "core-private.h"
#include <os/syslog.h>
#include <string.h>

// The kinds of work of the stack worker, in the order they run within a round
// of the scheduler. The messages of the drivers come first, since they bring the
// frames, results and state changes that the other kinds handle. Work that restores
// capacity (returns, transmit results) and changes the configuration (lifecycle,
// commands) comes before the work that uses them. The modules that have work of their own share one slot (see
// NetCoreGetModuleWorkSource).
enum __Work {
    WORK_ADAPTER = 0,
    WORK_STORAGE_RETURN,
    WORK_TX_RESULT,
    WORK_LIFECYCLE,
    WORK_COMMAND,
    WORK_MODULE,
    WORK_INGRESS,
    WORK_TIMER,
    WORK_COUNT
};

_Static_assert(WORK_COUNT <= NET_SCHEDULER_MAX_SOURCES, "the scheduler must have room for every kind of stack work");

/**
 * The scheduler configuration.
 */

// Fills in the scheduler configuration of the stack: the clock, the limits of
// a pass and one source per kind of work. Every source gets the same quota, unless
// the configuration gave the adapter source its own.
// The module slot is always filled in, because modules can be added after
// this runs. It has no work while no module has.
static void
__FillWorkConfig(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerConfig_t* workOut)
{
    uint32_t i;

    memset(workOut, 0, sizeof(*workOut));
    workOut->ClockContext = core->Config.ClockContext;
    workOut->Now = core->Config.Now;
    workOut->MaxItems = core->Config.MaxItemsPerPass;
    workOut->MaxPassNanoseconds = core->Config.MaxPassNanoseconds;

    workOut->SourceCount = WORK_COUNT;
    workOut->Sources[WORK_ADAPTER] = core->Config.Adapters;
    NetBridgeGetReturnSource(core->Bridge, &workOut->Sources[WORK_STORAGE_RETURN]);
    NetBridgeGetTxResultSource(core->Bridge, &workOut->Sources[WORK_TX_RESULT]);
    NetCoreGetLifecycleSource(core, &workOut->Sources[WORK_LIFECYCLE]);
    NetCoreGetCommandSource(core, &workOut->Sources[WORK_COMMAND]);
    NetCoreGetModuleWorkSource(core, &workOut->Sources[WORK_MODULE]);
    NetCoreGetIngressSource(core, &workOut->Sources[WORK_INGRESS]);
    NetCoreGetTimerSource(core, &workOut->Sources[WORK_TIMER]);

    for (i = 0; i < WORK_COUNT; i++) {
        if (workOut->Sources[i].RunOne != NULL && workOut->Sources[i].Quota == 0) {
            workOut->Sources[i].Quota = core->Config.SourceQuota;
        }
    }

    // A timer that comes due ends the pass, so it never waits for a long pass.
    workOut->Sources[WORK_TIMER].DeadlineEndsPass = true;
}

oserr_t
NetCoreInitScheduler(
    _In_ NetCore_t* core)
{
    NetSchedulerConfig_t work;
    oserr_t              oserr;

    __FillWorkConfig(core, &work);
    oserr = NetSchedulerInit(&core->Scheduler, &work);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: configuring the scheduler failed: %u", oserr);
        return oserr;
    }
    return OS_EOK;
}

/**
 * The pass.
 */

bool
NetCoreRunPass(
    _In_ NetCore_t* core)
{
    NetSchedulerPassResult_t result;
    uint64_t                 start = NetCoreReadClock(core);
    uint64_t                 end;
    uint64_t                 elapsed;

    NetSchedulerRunPass(&core->Scheduler, &result);

    // A pass that did nothing has nothing to end and is not measured, since an
    // idle pass says nothing about how long work items take. Otherwise the
    // modules finish what they collected over the items of the pass, and the
    // time at the end serves both.
    if (result.TotalItems != 0) {
        end = NetCoreReadClock(core);
        NetCoreEndModulePass(core, end);
        elapsed = end - start;
        core->Stats.Passes++;
        if (elapsed > core->Stats.PassMaxNanoseconds) {
            core->Stats.PassMaxNanoseconds = elapsed;
        }
        if (elapsed > core->Config.MaxPassNanoseconds) {
            core->Stats.PassOverruns++;
        }
    }

    // The pass may have removed an interface or returned the last received
    // buffer of a gone instance, which lets the bridge reuse a port entry.
    NetBridgeReleaseDrainedPorts(core->Bridge);
    return result.MoreWork;
}

uint64_t
NetCoreGetNextDeadline(
    _In_ NetCore_t* core)
{
    return NetSchedulerGetNextDeadline(&core->Scheduler);
}
