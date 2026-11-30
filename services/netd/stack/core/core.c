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
 * The stack object: creating and destroying it, the shutdown, the gate that
 * admits commands and the access to its bridge and statistics.
 */

#include "core-private.h"
#include <ddk/utils.h>
#include <stdlib.h>

// The most passes that one call of NetCoreShutdown runs. The limit only guards
// against a bridge that keeps producing work. It says nothing about time. The
// caller calls NetCoreShutdown again if the stack is not idle after them.
#define __SHUTDOWN_MAX_PASSES 1024

// Host tests can stop a submitter between entering the gate and publishing its
// command, which is the interval the shutdown has to account for.
#ifdef NET_CORE_TEST_HOOKS
void (*NetCoreTestSubmitPause)(void);
#endif

oserr_t
NetCoreFindInterface(
    _In_  NetCore_t*      core,
    _In_  uuid_t          device,
    _In_  uint32_t        port,
    _In_  uint64_t        instance,
    _Out_ NetInterface_t* entryOut)
{
    NetInterfaceRef_t ref;
    oserr_t           oserr;

    // A missing interface is a normal answer here, so the callers decide what
    // is worth a log line.
    oserr = NetInterfaceTableFind(core->Interfaces, device, port, &ref);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetInterfaceTableGet(core->Interfaces, &ref, entryOut);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (instance != 0 && entryOut->Binding.InstanceId != instance) {
        return OS_ENOENT;
    }
    return OS_EOK;
}

void
NetCoreWakeWorker(
    _In_ NetCore_t* core)
{
    if (core->Config.Wake == NULL) {
        return;
    }

    // The work is published before this call, and the runtime also wakes up
    // on a bounded timeout, so a failed wake-up only delays the work.
    (void)core->Config.Wake(core->Config.WakeContext);
}

/**
 * The path of an output frame to the bridge and of its result back.
 */

// Gets the transmit result of a frame of the output engine and hands it to
// the engine, which decides whether the request is finished or tries again.
// See NetBridgeTxResultFunction_t.
static void
__OnOutputFrameSent(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    NetCore_t* core = context;
    NetOutputOnTransmitted(core->Output, cookie, status, NetCoreReadClock(core));
}

// The three frame functions of the output engine. They hand its frames to
// the bridge, and the commit names the function above as the place the result
// goes. See NetOutputBeginFrame_t, NetOutputCommitFrame_t and
// NetOutputAbortFrame_t. The link frames of protocol modules reach the bridge
// through modules.c.
static oserr_t
__OutputBeginFrame(
    _In_  void*                  context,
    _In_  const NetBindingRef_t* binding,
    _In_  enum NetPacketClass    packetClass,
    _Out_ NetFrame_t*            frameOut)
{
    NetCore_t* core = context;
    return NetBridgeTxBegin(core->Bridge, binding, packetClass, frameOut);
}

static oserr_t
__OutputCommitFrame(
    _In_    void*       context,
    _InOut_ NetFrame_t* frame,
    _In_    uint64_t    cookie)
{
    NetCore_t*              core = context;
    NetBridgeTxCompletion_t completion = {
        .Function = __OnOutputFrameSent,
        .Context = core,
        .Cookie = cookie
    };
    return NetBridgeTxCommit(core->Bridge, frame, &completion);
}

static oserr_t
__OutputAbortFrame(
    _In_    void*       context,
    _InOut_ NetFrame_t* frame)
{
    NetCore_t* core = context;
    return NetBridgeTxAbort(core->Bridge, frame);
}

// Tells if the stack holds nothing right now: no record in the bridge, no
// request in the output engine, no packet or storage block in the packet
// layer, and no command waiting. Packets that a protocol module still holds
// count too, since they may be read. This says nothing about the submit gate,
// so another thread can still add a command afterwards.
static bool
__HoldsNothing(
    _In_ NetCore_t* core)
{
    NetPacketStats_t stats;
    uint32_t         i;

    // A module without an IsIdle function holds nothing between two calls.
    for (i = 0; i < core->ModuleCount; i++) {
        if (core->Modules[i].IsIdle != NULL && !core->Modules[i].IsIdle(core->Modules[i].Context)) {
            return false;
        }
    }

    NetPacketGetStats(core->Packets, &stats);
    return NetBridgeIsIdle(core->Bridge) &&
           NetOutputIsIdle(core->Output) &&
           !NetCommandQueueHasPending(&core->Commands) &&
           stats.PacketsInUse == 0 &&
           stats.InternalBlocksInUse == 0 &&
           stats.ExternalInUse == 0;
}

// Tells if nothing is in use anywhere in the stack and nothing can be added
// any more: the submit gate is closed and empty, and the stack holds nothing.
static bool
__IsIdle(
    _In_ NetCore_t* core)
{
    // The gate is read before the queue. A submitter publishes its command
    // before it leaves the gate (see util/gate.h), so the queue is really empty
    // if it is empty after the gate was found drained.
    return NetGateIsDrained(&core->SubmitGate) && __HoldsNothing(core);
}

// Frees the parts of a stack and the stack itself. The bridge is not freed
// here. The caller destroys it first, because the bridge can refuse. The
// output engine goes before the tables it points at. A part that was never
// created is skipped, so this also cleans up after a creation that failed
// halfway.
static void
__Teardown(
    _In_ NetCore_t* core)
{
    oserr_t  oserr;
    uint32_t i;

    // The modules go first, in the reverse order of adding, since they point
    // at the output engine and the tables below.
    for (i = core->ModuleCount; i > 0; i--) {
        if (core->Modules[i - 1].Destroy != NULL) {
            core->Modules[i - 1].Destroy(core->Modules[i - 1].Context);
        }
    }

    NetCommandQueueDestroy(&core->Commands);
    NetTimerQueueDestroy(core->Timers);
    if (core->Output != NULL) {
        oserr = NetOutputDestroy(core->Output);
        if (oserr != OS_EOK) {
            ERROR("NET-CORE: the output engine still holds requests at teardown: %u", oserr);
        }
    }
    NetAddressTableDestroy(core->Addresses);
    NetRouteTableDestroy(core->Routes);
    NetInterfaceTableDestroy(core->Interfaces);
    if (core->Packets != NULL) {
        // Nothing can be in use here. Callers check before they tear down, and
        // creation never hands out packets. A failure is still reported.
        oserr = NetPacketContextDestroy(core->Packets);
        if (oserr != OS_EOK) {
            ERROR("NET-CORE: the packet context still holds resources at teardown: %u", oserr);
        }
    }
    free(core);
}

/**
 * Creation. NetCoreCreate builds the stack from the helpers below.
 */

// Creates the tables and queues that hold the state of the stack. The packet
// context and the interface table come first, because the route and address
// tables keep a pointer to the interface table.
static oserr_t
__CreateTables(
    _In_ NetCore_t* core)
{
    const NetCoreConfig_t* config = &core->Config;
    oserr_t                oserr;

    oserr = NetPacketContextCreate(&config->Packets, &core->Packets);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: creating the packet context failed: %u", oserr);
        return oserr;
    }

    oserr = NetInterfaceTableCreate(config->MaxInterfaces, &core->Interfaces);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: creating the interface table failed: %u", oserr);
        return oserr;
    }

    oserr = NetRouteTableCreate(core->Interfaces, config->MaxRoutes, &core->Routes);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: creating the route table failed: %u", oserr);
        return oserr;
    }

    oserr = NetAddressTableCreate(core->Interfaces, config->MaxAddresses, &core->Addresses);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: creating the address table failed: %u", oserr);
        return oserr;
    }

    oserr = NetTimerQueueCreate(config->MaxTimers, &core->Timers);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: creating the timer queue failed: %u", oserr);
        return oserr;
    }

    oserr = NetCommandQueueInit(&core->Commands, config->MaxCommands);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: creating the command queue failed: %u", oserr);
        return oserr;
    }
    return OS_EOK;
}

// Creates the bridge on the packet context and the interface table of the
// stack. The bridge wakes the worker of the stack.
static oserr_t
__CreateBridge(
    _In_ NetCore_t* core)
{
    NetBridgeConfig_t bridgeConfig = core->Config.Bridge;
    oserr_t           oserr;

    bridgeConfig.Wake = core->Config.Wake;
    bridgeConfig.WakeContext = core->Config.WakeContext;
    oserr = NetBridgeCreate(&bridgeConfig, core->Packets, core->Interfaces, &core->Bridge);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: creating the bridge failed: %u", oserr);
        return oserr;
    }
    return OS_EOK;
}

// Creates the IP output engine. The stack supplies its frame functions,
// which begin, commit and abort a frame in the bridge. The neighbor and IP modules set their own
// functions on the engine when they are added.
static oserr_t
__CreateOutputEngine(
    _In_ NetCore_t* core)
{
    NetOutputConfig_t outputConfig = core->Config.Output;
    oserr_t           oserr;

    outputConfig.BeginFrame = __OutputBeginFrame;
    outputConfig.CommitFrame = __OutputCommitFrame;
    outputConfig.AbortFrame = __OutputAbortFrame;
    outputConfig.FrameContext = core;
    oserr = NetOutputCreate(
        core->Interfaces,
        core->Routes,
        core->Addresses,
        core->Packets,
        &outputConfig,
        &core->Output
    );
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: creating the output engine failed: %u", oserr);
        return oserr;
    }
    return OS_EOK;
}

// Creates the bridge and the output engine, and points their callbacks at the
// stack. The tables must exist.
static oserr_t
__CreateEngines(
    _In_ NetCore_t* core)
{
    oserr_t oserr;

    oserr = __CreateBridge(core);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return __CreateOutputEngine(core);
}

// Frees a stack whose creation failed. Nothing was handed out yet, so every
// part that exists can go.
static void
__DestroyUnfinished(
    _In_ NetCore_t* core)
{
    oserr_t oserr;

    if (core->Bridge != NULL) {
        oserr = NetBridgeDestroy(core->Bridge);
        if (oserr != OS_EOK) {
            ERROR("NET-CORE: destroying the bridge of an unfinished stack failed: %u", oserr);
        }
    }
    __Teardown(core);
}

// Checks the functions and the limits of a configuration that the stack reads
// itself. The rule that rejects a configuration is logged, so the caller of
// NetCoreCreate can tell what to correct. The limits of the parts, such as the
// packet context and the bridge, are checked when each part is created.
static bool
__IsValidConfig(
    _In_ const NetCoreConfig_t* config)
{
    if (config->Now == NULL) {
        ERROR("NET-CORE: the configuration has no clock function");
        return false;
    }

    if (config->LinkFrameResult == NULL) {
        ERROR("NET-CORE: the configuration has no completion function for link frames");
        return false;
    }

    // Every interface has its own port entry in the bridge. The bridge checks
    // that MaxPorts fits its own tables (NET_BRIDGE_MAX_PORTS).
    if (config->MaxInterfaces == 0 || config->MaxInterfaces > config->Bridge.MaxPorts) {
        ERROR("NET-CORE: %u interfaces is outside the range 1 to %u, the ports of the bridge",
              config->MaxInterfaces, config->Bridge.MaxPorts);
        return false;
    }

    if (config->MaxAddresses == 0) {
        ERROR("NET-CORE: the configuration has no room for an address");
        return false;
    }

    // The scheduler of the stack needs a quota for its work sources and both
    // limits of a pass (see NetSchedulerInit in util/scheduler.h).
    if (config->SourceQuota == 0) {
        ERROR("NET-CORE: the configuration gives the work sources no quota");
        return false;
    }

    if (config->MaxItemsPerPass == 0) {
        ERROR("NET-CORE: the configuration allows no items in a pass");
        return false;
    }

    if (config->MaxPassNanoseconds == 0) {
        ERROR("NET-CORE: the configuration allows a pass no time");
        return false;
    }
    return true;
}

oserr_t
NetCoreCreate(
    _In_  const NetCoreConfig_t* config,
    _Out_ NetCore_t**            coreOut)
{
    NetCore_t* core;
    oserr_t    oserr;

    if (config == NULL || coreOut == NULL) {
        ERROR("NET-CORE: creating a stack needs a configuration and a pointer that receives the stack");
        return OS_EINVALPARAMS;
    }

    if (!__IsValidConfig(config)) {
        return OS_EINVALPARAMS;
    }

    core = calloc(1, sizeof(NetCore_t));
    if (core == NULL) {
        ERROR("NET-CORE: failed to allocate the stack");
        return OS_EOOM;
    }
    core->Config = *config;
    core->State = NET_CORE_RUNNING;
    NetGateInit(&core->SubmitGate);

    // The tables come first, since the engines keep pointers to them. The
    // scheduler comes last, because its work sources use every other part.
    oserr = __CreateTables(core);
    if (oserr != OS_EOK) {
        goto failed;
    }

    oserr = __CreateEngines(core);
    if (oserr != OS_EOK) {
        goto failed;
    }
    NetEthernetDispatcherInit(&core->Ethernet, core->Packets);

    oserr = NetCoreInitScheduler(core);
    if (oserr != OS_EOK) {
        goto failed;
    }

    *coreOut = core;
    return OS_EOK;

failed:
    __DestroyUnfinished(core);
    return oserr;
}

oserr_t
NetCoreDestroy(
    _In_ NetCore_t* core)
{
    oserr_t oserr;

    // A stack that still holds something is refused before anything is
    // changed. It stays in place and usable, and its submit gate is left as it
    // was.
    if (!__HoldsNothing(core)) {
        WARNING("NET-CORE: refusing to destroy a stack that still holds resources");
        return OS_EBUSY;
    }

    // Close the gate, then check again. A submitter that got in before the
    // gate closed is a caller error. The stack is refused then, and it takes
    // no new commands from here on.
    NetGateClose(&core->SubmitGate);
    if (!__IsIdle(core)) {
        WARNING("NET-CORE: refusing to destroy a stack that another thread still submits to");
        return OS_EBUSY;
    }

    oserr = NetBridgeDestroy(core->Bridge);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: destroying the bridge of an idle stack failed: %u", oserr);
        return oserr;
    }
    __Teardown(core);
    return OS_EOK;
}

oserr_t
NetCoreSubmit(
    _In_ NetCore_t*          core,
    _In_ const NetCommand_t* command)
{
    oserr_t oserr;

    if (command == NULL || command->Type <= NET_COMMAND_NONE || command->Type > NET_COMMAND_CALL ||
        (command->Type == NET_COMMAND_CALL && command->Function == NULL)) {
        return OS_EINVALPARAMS;
    }

    // The gate is closed once a shutdown or a destroy has started, and the
    // command is then refused (see util/gate.h).
    if (!NetGateEnter(&core->SubmitGate)) {
        return OS_ENOTCONNECTED;
    }

    // A full queue is a normal answer, so a refused command is not logged. The
    // command is published even if the wake-up fails.
    NET_TEST_HOOK(NetCoreTestSubmitPause);
    oserr = NetCommandQueueSubmit(&core->Commands, command);
    if (oserr == OS_EOK) {
        NetCoreWakeWorker(core);
    }

    // Nothing of the stack is used after this (see NetGateLeave).
    NetGateLeave(&core->SubmitGate);
    return oserr;
}

oserr_t
NetCoreSetAdminState(
    _In_ NetCore_t* core,
    _In_ uuid_t     device,
    _In_ uint32_t   port,
    _In_ uint64_t   instance,
    _In_ bool       adminUp)
{
    NetInterface_t entry;
    oserr_t        oserr;

    oserr = NetCoreFindInterface(core, device, port, instance, &entry);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return NetInterfaceTableSetAdminState(core->Interfaces, &entry.Self, adminUp);
}

oserr_t
NetCoreShutdown(
    _In_ NetCore_t* core)
{
    uint32_t pass;
    uint32_t i;

    // Commands that were accepted still run, and their completions are reported.
    NetGateClose(&core->SubmitGate);
    NetBridgeStopAdmission(core->Bridge);

    // The output engine and the protocol modules stop taking new work and give
    // up what they hold. This happens once, on the first call. The engine goes
    // first, so the modules still get the end of every request they submitted.
    // The modules report when they are done through IsIdle.
    if (core->State == NET_CORE_RUNNING) {
        core->State = NET_CORE_SHUTTING_DOWN;
        NetOutputQuiesce(core->Output);
        for (i = 0; i < core->ModuleCount; i++) {
            if (core->Modules[i].Quiesce != NULL) {
                core->Modules[i].Quiesce(core->Modules[i].Context);
            }
        }
    }

    // Finish what can be finished without the adapter.
    for (pass = 0; pass < __SHUTDOWN_MAX_PASSES && NetCoreRunPass(core); pass++) {
    }
    return __IsIdle(core) ? OS_EOK : OS_EBUSY;
}

NetBridge_t*
NetCoreGetBridge(
    _In_ NetCore_t* core)
{
    return core->Bridge;
}

void
NetCoreGetStats(
    _In_  NetCore_t*      core,
    _Out_ NetCoreStats_t* statsOut)
{
    *statsOut = core->Stats;
}