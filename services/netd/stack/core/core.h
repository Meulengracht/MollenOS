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
 * The core of the stack: one object (NetCore_t) that holds the packet context,
 * the interface and route tables, the timers and the adapter bridge, and runs
 * them in bounded passes. The comments call this object the stack, and the
 * thread that runs it the stack worker.
 *
 * Only the stack worker thread may call the functions in this header, with
 * two exceptions. Any thread may call NetCoreSubmit. The runtime creates and
 * destroys the stack and calls NetCoreGetBridge from the thread that starts
 * and stops it. Other threads never change stack state directly. They submit
 * a command (see command.h) and the worker runs it between packet handlers.
 * The worker never reads a clock or waits by itself. The runtime
 * (runtime/runtime.h) or a test supplies the time and decides when to sleep,
 * which keeps every pass deterministic.
 *
 * The source files of the stack, and what each one holds, are listed in
 * core-private.h.
 */

#ifndef __NETD_CORE_CORE_H__
#define __NETD_CORE_CORE_H__

#include "../wire/bridge/bridge.h"
#include "command.h"
// The module interface also brings the timer queue (util/timer.h) and the
// Ethernet dispatcher (link/ethernet.h) that the stack object holds.
#include "module.h"
#include "../routing/output/output.h"

typedef struct NetCore NetCore_t;

/**
 * @brief Everything a stack needs. Packets, Bridge and the capacities are
 * allocated once, by NetCoreCreate. MaxInterfaces is at most Bridge.MaxPorts.
 *
 * Bridge holds the limits of the bridge and the registry it calls. The stack
 * connects the bridge to its worker, so it overwrites Bridge.Wake and
 * Bridge.WakeContext. The caller leaves those empty.
 *
 * Now reads the clock of the stack, with ClockContext as its context. Wake
 * wakes the thread that runs the stack, with WakeContext as its context. Any
 * thread may call it, and it may be NULL when the caller runs the passes
 * itself. The bridge calls it from its hooks too.
 *
 * Random supplies 32-bit random values for protocol modules (ephemeral ports,
 * transaction IDs and delays), with RandomContext as its context. It is
 * optional and may be NULL, in which case NetModuleServices_t.Random returns 0.
 *
 * Adapters is the work source that reads the messages of the drivers. It runs first
 * in every round of a pass, because a message brings frames, results and state
 * changes for the sources behind it. The caller fills in the whole source with its
 * quota, since the stack knows nothing about the drivers. A quota of zero gives it
 * SourceQuota. A test without drivers leaves the source empty.
 *
 * LinkFrameResult receives the transmit results of link frames that did not
 * come from the IP output engine, with LinkFrameResultContext as its context.
 * The result of an IP packet goes to the completion that its sender named.
 */
typedef struct NetCoreConfig {
    NetPacketConfig_t           Packets;
    NetBridgeConfig_t           Bridge;
    NetSchedulerSource_t        Adapters;
    uint32_t                    MaxInterfaces;
    uint32_t                    MaxRoutes;
    uint32_t                    MaxAddresses;
    uint32_t                    MaxTimers;
    // Size of the command queue. Must be a power of two.
    uint32_t                    MaxCommands;
    // Limits of one pass (see util/scheduler.h). SourceQuota is the most items
    // of one work source that a pass runs. MaxItemsPerPass and
    // MaxPassNanoseconds limit the pass as a whole.
    uint32_t                    SourceQuota;
    uint32_t                    MaxItemsPerPass;
    uint64_t                    MaxPassNanoseconds;
    uint64_t                    (*Now)(void* context);
    void*                       ClockContext;
    oserr_t                     (*Wake)(void* context);
    void*                       WakeContext;
    NetRandomFn_t               Random;
    void*                       RandomContext;
    NetBridgeTxResultFunction_t LinkFrameResult;
    void*                       LinkFrameResultContext;
} NetCoreConfig_t;

/**
 * @brief Counters of the worker itself. The packet layer, the bridge and the
 * Ethernet dispatcher have their own.
 */
typedef struct NetCoreStats {
    // Received frames of an adapter instance that is not attached to an interface.
    uint64_t RxStaleInterface;
    // Received frames dropped because the core had no descriptor or record.
    uint64_t RxAdmissionRefused;
    // Received frames that the Ethernet dispatcher failed on and left behind.
    // The stack gave them up itself. This counts defects, not bad traffic.
    uint64_t RxDispatchFailed;
    uint64_t TimersDispatched;
    uint64_t TimersUnhandled;
    uint64_t InterfacesAdded;
    uint64_t InterfacesRemoved;
    uint64_t BindingsAttached;
    uint64_t BindingsDetached;
    // Adapters that were attached with fewer transmit slots than the frames
    // one interface may have with its adapter (Bridge.TxPerInterface plus
    // Bridge.TxControlReserve). Each one was logged. On such an adapter a
    // frame can be admitted and then find no slot.
    uint64_t BindingsShortOfTxSlots;
    // Latency measurements. A pass should end within MaxPassNanoseconds, plus
    // at most one item per work source. PassOverruns counts the passes that did
    // not, which means one work item took long, for example while it waited for
    // the adapter registry lock. TimerLate is how long after its deadline a
    // timer was dispatched, summed over TimersDispatched timers, with the
    // largest.
    uint64_t Passes;
    uint64_t PassOverruns;
    uint64_t PassMaxNanoseconds;
    uint64_t TimerLateTotalNanoseconds;
    uint64_t TimerLateMaxNanoseconds;
} NetCoreStats_t;

// The most modules a stack can hold.
#define NET_CORE_MAX_MODULES 16

/**
 * @brief Creates a stack. Nothing is connected to the adapter registry yet.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a configuration
 *         that breaks a rule, OS_EOOM, or the error of the first part that
 *         could not be created. The reason of a refusal is logged.
 */
__EXTERN oserr_t
NetCoreCreate(
    _In_  const NetCoreConfig_t* config,
    _Out_ NetCore_t**            coreOut);

/**
 * @brief Frees a stack. It refuses while the bridge, the packet layer or a
 * module still holds anything, or a command still waits, since adapter buffers
 * may still be in use. Such a refusal changes nothing: the stack stays usable
 * and still takes commands if it did before.
 *
 * No other thread may submit a command while this runs. If one does, the stack
 * is refused as well, and it takes no new commands from then on.
 *
 * @return OS_EOK or OS_EBUSY.
 */
__EXTERN oserr_t
NetCoreDestroy(
    _In_ NetCore_t* core);

/**
 * @brief Runs one bounded pass.
 *
 * @return true if work remains and another pass should start without sleeping.
 */
__EXTERN bool
NetCoreRunPass(
    _In_ NetCore_t* core);

/**
 * @return The earliest time at which the worker will have work although it
 *         has none now, or NET_TIME_NONE. The runtime sleeps until then.
 */
__EXTERN uint64_t
NetCoreGetNextDeadline(
    _In_ NetCore_t* core);

/**
 * @brief Fills in what the stack offers to protocol modules (see
 * module.h). A module is created with this value.
 */
__EXTERN void
NetCoreGetServices(
    _In_  NetCore_t*           core,
    _Out_ NetModuleServices_t* servicesOut);

/**
 * @brief Adds a protocol module (see NetModule_t in module.h). The stack
 * then hands the module its frames, timers and interface events, runs its
 * work, lets it take part in the shutdown, and frees it when the stack is
 * destroyed. Call it before the worker starts, or on the worker.
 *
 * Everything is checked before anything is changed, so a refusal leaves the
 * stack as it was and the module with the caller.
 *
 * @param moduleOut Optional. Receives the number of the module, for the Module
 *        field of its timer events.
 * @return OS_EOK, OS_EINVALPARAMS for a module without a name, with
 *         EtherTypes but no Receive function, or with only one of the two
 *         functions of Work, OS_EEXISTS if an EtherType has a handler, OS_EBUSY
 *         if the module table or the handler table is full, or
 *         OS_ENOTCONNECTED if the stack is shutting down.
 */
__EXTERN oserr_t
NetCoreAddModule(
    _In_  NetCore_t*         core,
    _In_  const NetModule_t* module,
    _Out_ uint32_t*          moduleOut);

/**
 * @brief Submits a command for the worker. Any thread may call this. The
 * command is copied. The worker runs it in order with the other work and then
 * reports the result to the completion function of the command.
 *
 * @return OS_EOK if the command was queued, OS_EINVALPARAMS for an unknown
 *         type, OS_EBUSY if the queue is full, or OS_ENOTCONNECTED if the stack
 *         is shutting down. No completion follows a failed submit. Every command
 *         that returns OS_EOK is run and reported, also when shutdown is in
 *         progress, because shutdown and destroy wait for submitters that are
 *         inside this function. The caller must not use the stack after destroy.
 */
__EXTERN oserr_t
NetCoreSubmit(
    _In_ NetCore_t*          core,
    _In_ const NetCommand_t* command);

/**
 * @brief Stops admission, cancels transmits that have not reached the adapter
 * and runs until nothing is left to do locally. Transmits that the adapter
 * already has and receive buffers that cannot be returned keep their records.
 *
 * @return OS_EOK if the stack is idle and can be destroyed, or OS_EBUSY if it
 *         is waiting for the adapter, a module or a submitter. Call it again
 *         when more hooks have run. Time alone never makes a record
 *         free.
 */
__EXTERN oserr_t
NetCoreShutdown(
    _In_ NetCore_t* core);

/**
 * @brief Returns the bridge of the stack. The runtime uses it to install the
 * hooks of the bridge in the adapter registry and to read the fault state and
 * the statistics of the bridge. Protocol modules get the other parts of the
 * stack through NetCoreGetServices.
 */
__EXTERN NetBridge_t*
NetCoreGetBridge(
    _In_ NetCore_t* core);

__EXTERN void
NetCoreGetStats(
    _In_  NetCore_t*      core,
    _Out_ NetCoreStats_t* statsOut);

#endif //!__NETD_CORE_CORE_H__
