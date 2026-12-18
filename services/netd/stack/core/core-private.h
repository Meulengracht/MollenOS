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
 * Private state of the stack worker, shared by the source files of the stack:
 *
 *   core.c              the stack object: create, destroy, shutdown, the
 *                       submit gate, the administrative state of an interface
 *                       and the access to the bridge and the statistics
 *   pass.c              the pass: the order of the work sources, their quotas,
 *                       running a pass and its latency counters
 *   ingress.c           the receive work source: received frames become
 *                       packets and go to the Ethernet dispatcher
 *   lifecycle.c         the lifecycle work source: keeps the interface table
 *                       in line with the bridge
 *   command-handlers.c  the command work source: runs the worker commands
 *   modules.c           the protocol modules: what the stack offers them,
 *                       adding them, and the timer work source, the work
 *                       source of the modules and the interface events that
 *                       reach them
 *
 * command-queue.c (the queue of worker commands) has its own header.
 *
 * Code outside these files must use core.h and never include this header.
 * The host tests are the one exception. They include it through
 * testing/net/core_access.h to look inside a stack.
 * Everything here runs on the stack worker thread, except the submit gate,
 * which any thread may enter. See docs/threading.md for the other threads.
 *
 * Tables that other parts call, such as a work source or the services of a
 * protocol module, carry the stack as a void* context, because those parts
 * cannot name NetCore_t. Some functions in these tables only turn the context
 * back into the stack and call a typed function. Their comments name the
 * table entry they fill.
 */

#ifndef __NETD_CORE_CORE_PRIVATE_H__
#define __NETD_CORE_CORE_PRIVATE_H__

#include "core.h"
#include "command-queue.h"
#include "../base/util/gate.h"
#include "../base/util/testhook.h"
#include "../base/util/scheduler.h"

/**
 * @brief Where the stack is in its life, as the worker sees it. Admission of
 * commands is not part of it. The submit gate tracks that, because other
 * threads read it.
 */
enum NetCoreState {
    NET_CORE_RUNNING = 0,
    // NetCoreShutdown has told the output engine and the protocol modules to
    // stop. This happens once, and the stack never runs normally again.
    NET_CORE_SHUTTING_DOWN
};

struct NetCore {
    NetCoreConfig_t         Config;
    enum NetCoreState       State;
    NetPacketContext_t*     Packets;
    NetInterfaceTable_t*    Interfaces;
    NetRouteTable_t*        Routes;
    NetAddressTable_t*      Addresses;
    NetOutput_t*            Output;
    NetTimerQueue_t*        Timers;
    NetCommandQueue_t       Commands;
    // Admission of commands (see util/gate.h). A submitter is inside the gate
    // for the whole of NetCoreSubmit, and shutdown closes it. Shutdown can
    // then tell when no submitter is left that could still publish a command.
    NetGate_t               SubmitGate;
    // The modules of the stack, in the order they were added. The index of a
    // module is the number in the Module field of its timer events.
    NetModule_t             Modules[NET_CORE_MAX_MODULES];
    uint32_t                ModuleCount;
    // The module whose Work source is asked first for the next item of the
    // module slot of the pass. It moves past every module that ran an item, so
    // the modules that have work take turns. It can equal ModuleCount, and is
    // taken modulo ModuleCount when it is used.
    uint32_t                NextWorkModule;
    NetBridge_t*            Bridge;
    NetEthernetDispatcher_t Ethernet;
    NetScheduler_t          Scheduler;
    // The removal revision that was last applied, per port entry of the bridge.
    // An event can repeat the revision of a removal, and this keeps one
    // physical removal from removing the interface twice.
    uint64_t                RemovalSeen[NET_BRIDGE_MAX_PORTS];
    NetCoreStats_t          Stats;
};

/**
 * The functions below are internal to the stack. They cross its source files,
 * so they cannot be static, but nothing outside core/ may call them. All of
 * them run on the stack worker thread.
 */

/**
 * @brief Reads the clock of the stack, in monotonic nanoseconds.
 */
static inline uint64_t
NetCoreReadClock(
    _In_ NetCore_t* core)
{
    return core->Config.Now(core->Config.ClockContext);
}

/**
 * @brief Finds the logical interface of a device and port (core.c).
 *
 * @param instance A nonzero instance must be the adapter that is attached now,
 *        so work that was prepared for a replaced driver never reaches its
 *        successor. Zero accepts any adapter, or none. That is for
 *        configuration that belongs to the interface itself.
 * @param entryOut Receives a copy of the interface entry on success.
 * @return OS_EOK, or OS_ENOENT if there is no such interface or the instance
 *         is not attached to it.
 */
oserr_t
NetCoreFindInterface(
    _In_  NetCore_t*      core,
    _In_  uuid_t          device,
    _In_  uint32_t        port,
    _In_  uint64_t        instance,
    _Out_ NetInterface_t* entryOut);

/**
 * @brief Changes the administrative state of the logical interface of a device
 * and port (core.c). Frames only leave through an interface that is
 * administratively up. The state stays when the driver is replaced. Worker
 * thread only. Other threads use NET_COMMAND_SET_ADMIN_STATE.
 *
 * @param instance Zero for any adapter, or the adapter instance that must be
 *        attached. A different instance on the device and port is not matched.
 * @return OS_EOK, or OS_ENOENT if there is no such interface or the instance is
 *         not attached to it.
 */
oserr_t
NetCoreSetAdminState(
    _In_ NetCore_t* core,
    _In_ uuid_t     device,
    _In_ uint32_t   port,
    _In_ uint64_t   instance,
    _In_ bool       adminUp);

/**
 * @brief Wakes the worker after another thread added work for it (core.c). It
 * calls the Wake function of the configuration, if there is one. A failure is
 * not reported, because the work is found anyway: the runtime also wakes up
 * on a bounded timeout. Any thread may call it.
 */
void
NetCoreWakeWorker(
    _In_ NetCore_t* core);

/**
 * @brief Sets up the scheduler of the stack with one work source per kind of
 * work, in the order they run (pass.c). Every part of the stack that a source
 * uses must exist.
 *
 * @return OS_EOK, or the error of NetSchedulerInit, which is logged.
 */
oserr_t
NetCoreInitScheduler(
    _In_ NetCore_t* core);

/**
 * Work sources of the stack itself. Each one fills in the context and the
 * functions of its source. The quota and DeadlineEndsPass are left zero, since
 * the pass decides them (pass.c).
 */

/**
 * @brief The receive source: one received buffer of the bridge per item
 * (ingress.c).
 */
void
NetCoreGetIngressSource(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerSource_t* sourceOut);

/**
 * @brief The lifecycle source: one changed port entry of the bridge per item
 * (lifecycle.c).
 */
void
NetCoreGetLifecycleSource(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerSource_t* sourceOut);

/**
 * @brief The command source: one worker command per item (command-handlers.c).
 */
void
NetCoreGetCommandSource(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerSource_t* sourceOut);

/**
 * @brief The timer source: one expired timer per item, handed to the module
 * that scheduled it (modules.c).
 */
void
NetCoreGetTimerSource(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerSource_t* sourceOut);

/**
 * @brief The module source: one item of the Work source of one module per item
 * (modules.c). The modules that have work take turns. The module table is read
 * each time the source runs, so a module that is added later takes part too.
 */
void
NetCoreGetModuleWorkSource(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerSource_t* sourceOut);

/**
 * @brief Removes a logical interface with its routes and addresses
 * (lifecycle.c).
 *
 * @param entry Current entry of the interface.
 * @return OS_EOK, OS_EBUSY while an adapter is attached, or the error of the
 *         interface table.
 */
oserr_t
NetCoreRemoveInterface(
    _In_ NetCore_t*            core,
    _In_ const NetInterface_t* entry);

/**
 * @brief Calls OnPassEnd of every module that has it, in the order the modules
 * were added (modules.c). A pass that ran at least one item calls it after
 * the last one.
 */
void
NetCoreEndModulePass(
    _In_ NetCore_t* core,
    _In_ uint64_t   now);

/**
 * @brief Tells every module that an interface changed. The modules are called
 * at once, in the order they were added (modules.c).
 *
 * @param entry The interface entry of the event (see NetInterfaceEvent_t).
 */
void
NetCoreNotifyInterface(
    _In_ NetCore_t*                 core,
    _In_ enum NetInterfaceEventKind kind,
    _In_ const NetInterface_t*      entry);

#ifdef NET_CORE_TEST_HOOKS
/**
 * Pause hook of the host tests (see util/testhook.h). The submit of a command
 * runs it after it entered the submit gate and before it publishes the
 * command (core.c).
 */
extern void (*NetCoreTestSubmitPause)(void);
#endif

#endif //!__NETD_CORE_CORE_PRIVATE_H__
