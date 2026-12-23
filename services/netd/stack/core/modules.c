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
 * The side of the stack in the protocol module interface (see module.h):
 * what the stack offers to a module, adding a module, and handing a module its
 * interface events, its timers, its own work and the end of every pass. The
 * timers are the timer work source of the pass, and the work of the modules
 * is the module source (see pass.c).
 *
 * Which protocol modules a stack gets is decided in runtime/protocols.c.
 */

#include "core-private.h"
#include <ddk/utils.h>

/**
 * What the stack offers to a module.
 */

// Sends a link frame of a protocol module. See
// NetModuleServices_t.SendLinkFrame. The frame is begun on the binding,
// written into the adapter slot and committed, all in this call, so no frame
// stays open. The module is not told the result. It goes to the
// LinkFrameResult function of the configuration, with a cookie of zero, since
// nothing tells the link frames apart.
static oserr_t
__SendLinkFrame(
    _In_ void*                       context,
    _In_ const NetBindingRef_t*      binding,
    _In_ enum NetPacketClass         packetClass,
    _In_ const NetEthernetMessage_t* linkFrame)
{
    NetCore_t*              core = context;
    NetBridgeTxCompletion_t completion = {
        .Function = core->Config.LinkFrameResult,
        .Context = core->Config.LinkFrameResultContext,
        .Cookie = 0
    };
    NetFrame_t              frame;
    oserr_t                 oserr;
    oserr_t                 abortStatus;

    // Link frames are control frames, which are not counted per sender. The
    // bridge refuses a link frame of the data class.
    oserr = NetBridgeTxBegin(core->Bridge, binding, packetClass, NET_FRAME_SENDER_NONE, &frame);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetEthernetAppendMessage(&frame, linkFrame);
    if (oserr != OS_EOK) {
        // The caller gets the error of the message. A failed abort is only
        // logged, and the bridge finds the frame at its next begin.
        abortStatus = NetBridgeTxAbort(core->Bridge, &frame);
        if (abortStatus != OS_EOK) {
            ERROR("NET-CORE: aborting a link frame that could not be written failed: %u", abortStatus);
        }
        return oserr;
    }

    // A commit that fails has ended the frame itself.
    return NetBridgeTxCommit(core->Bridge, &frame, &completion);
}

// See NetModuleServices_t.AddModule.
static oserr_t
__AddModule(
    _In_  void*              context,
    _In_  const NetModule_t* module,
    _Out_ uint32_t*          moduleOut)
{
    return NetCoreAddModule(context, module, moduleOut);
}

// See NetModuleServices_t.WakeWorker.
static void
__WakeWorker(
    _In_ void* context)
{
    NetCoreWakeWorker(context);
}

// See NetModuleServices_t.Random.
static uint32_t
__Random(
    _In_ void* context)
{
    NetCore_t* core = context;

    if (core->Config.Random == NULL) {
        return 0;
    }
    return core->Config.Random(core->Config.RandomContext);
}

void
NetCoreGetServices(
    _In_  NetCore_t*           core,
    _Out_ NetModuleServices_t* servicesOut)
{
    servicesOut->Packets = core->Packets;
    servicesOut->Interfaces = core->Interfaces;
    servicesOut->Routes = core->Routes;
    servicesOut->Addresses = core->Addresses;
    servicesOut->Output = core->Output;
    servicesOut->Timers = core->Timers;
    servicesOut->CoreContext = core;
    servicesOut->SendLinkFrame = __SendLinkFrame;
    servicesOut->AddModule = __AddModule;
    servicesOut->WakeWorker = __WakeWorker;
    servicesOut->Random = __Random;
}

/**
 * Adding modules.
 */

oserr_t
NetCoreAddModule(
    _In_  NetCore_t*         core,
    _In_  const NetModule_t* module,
    _Out_ uint32_t*          moduleOut)
{
    oserr_t oserr;

    if (core == NULL || module == NULL || module->Name == NULL ||
        (module->EtherTypeCount != 0 && (module->EtherTypes == NULL || module->Receive == NULL)) ||
        (module->Work.HasWork == NULL) != (module->Work.RunOne == NULL)) {
        return OS_EINVALPARAMS;
    }
    if (core->ModuleCount == NET_CORE_MAX_MODULES) {
        return OS_EBUSY;
    }
    // A module cannot join a stack that is already shutting down.
    if (core->State != NET_CORE_RUNNING || NetGateIsClosed(&core->SubmitGate)) {
        return OS_ENOTCONNECTED;
    }

    // This is the only step that can still be refused, and it registers all
    // the EtherTypes or none. The module is therefore added as a whole.
    oserr = NetEthernetRegisterAll(&core->Ethernet, module->EtherTypes, module->EtherTypeCount,
                                   module->Receive, module->Context);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (moduleOut != NULL) {
        *moduleOut = core->ModuleCount;
    }
    core->Modules[core->ModuleCount++] = *module;
    // The list of EtherTypes is only valid during this call.
    core->Modules[core->ModuleCount - 1].EtherTypes = NULL;
    return OS_EOK;
}

/**
 * Events of the modules.
 */

void
NetCoreNotifyInterface(
    _In_ NetCore_t*                 core,
    _In_ enum NetInterfaceEventKind kind,
    _In_ const NetInterface_t*      entry)
{
    NetInterfaceEvent_t event;
    uint64_t            now = NetCoreReadClock(core);
    uint32_t            i;

    event.Kind = kind;
    event.Interface = *entry;
    for (i = 0; i < core->ModuleCount; i++) {
        if (core->Modules[i].OnInterfaceEvent != NULL) {
            core->Modules[i].OnInterfaceEvent(core->Modules[i].Context, now, &event);
        }
    }
}

void
NetCoreEndModulePass(
    _In_ NetCore_t* core,
    _In_ uint64_t   now)
{
    uint32_t i;

    for (i = 0; i < core->ModuleCount; i++) {
        if (core->Modules[i].OnPassEnd != NULL) {
            core->Modules[i].OnPassEnd(core->Modules[i].Context, now);
        }
    }
}

// Tells if the earliest timer of the timer queue is due.
static bool
__TimerHasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetCore_t* core = context;
    return NetTimerGetNextDeadline(core->Timers) <= now;
}

// Takes one expired timer and hands its event to the module that scheduled it.
// How late the timer runs is added to the latency counters of the stack.
static void
__TimerRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetCore_t*      core = context;
    NetTimerEvent_t event;
    uint64_t        deadline = NetTimerGetNextDeadline(core->Timers);

    // The timer is gone before its event is delivered, so the handler can
    // schedule the same timer again.
    if (NetTimerPopExpired(core->Timers, now, &event) != OS_EOK) {
        return;
    }
    if (now > deadline) {
        core->Stats.TimerLateTotalNanoseconds += now - deadline;
        if (now - deadline > core->Stats.TimerLateMaxNanoseconds) {
            core->Stats.TimerLateMaxNanoseconds = now - deadline;
        }
    }
    // The event names the module that scheduled it. An event that names no
    // module, or a module without a timer function, is counted and dropped.
    if (event.Module < core->ModuleCount && core->Modules[event.Module].OnTimer != NULL) {
        core->Stats.TimersDispatched++;
        core->Modules[event.Module].OnTimer(core->Modules[event.Module].Context, now, &event);
    } else {
        core->Stats.TimersUnhandled++;
    }
}

static uint64_t
__TimerNextDeadline(
    _In_ void* context)
{
    NetCore_t* core = context;
    return NetTimerGetNextDeadline(core->Timers);
}

void
NetCoreGetTimerSource(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    *sourceOut = (NetSchedulerSource_t) {
        .Context = core,
        .HasWork = __TimerHasWork,
        .RunOne = __TimerRunOne,
        .NextDeadline = __TimerNextDeadline
    };
}

/**
 * The work of the modules. The modules that have a Work source share one slot
 * of the pass. Each item of the slot is one item of one module, and the module
 * that is asked first moves on after every item, so one module with a lot of
 * work cannot keep another one from running.
 */

// Tells if the Work source of a module has an item ready. A module without a
// Work source never has.
static bool
__ModuleHasWork(
    _In_ const NetModule_t* module,
    _In_ uint64_t           now)
{
    return module->Work.HasWork != NULL && module->Work.HasWork(module->Work.Context, now);
}

static bool
__ModulesHaveWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetCore_t* core = context;
    uint32_t   i;

    for (i = 0; i < core->ModuleCount; i++) {
        if (__ModuleHasWork(&core->Modules[i], now)) {
            return true;
        }
    }
    return false;
}

// Runs one item of the first module that has work, starting at
// NextWorkModule, and makes the module after it the first one to ask next
// time. The modules are asked again here instead of trusting the answer of
// __ModulesHaveWork, so the item always goes to a module that has one now.
static void
__ModulesRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetCore_t*   core = context;
    NetModule_t* module;
    uint32_t     index;
    uint32_t     i;

    for (i = 0; i < core->ModuleCount; i++) {
        index = (core->NextWorkModule + i) % core->ModuleCount;
        module = &core->Modules[index];
        if (__ModuleHasWork(module, now)) {
            core->NextWorkModule = index + 1;
            module->Work.RunOne(module->Work.Context, now);
            return;
        }
    }
}

void
NetCoreGetModuleWorkSource(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    *sourceOut = (NetSchedulerSource_t) {
        .Context = core,
        .HasWork = __ModulesHaveWork,
        .RunOne = __ModulesRunOne
    };
}
