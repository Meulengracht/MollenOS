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
 * The interface between the stack and a protocol module.
 *
 * A protocol module is a part of the stack that implements a protocol, such as
 * ARP or IPv4, or that configures interfaces. This header holds the two types
 * a module is written against:
 *
 *   NetModuleServices_t  what the stack offers to a module
 *   NetModule_t          what a module offers to the stack
 *
 * A module is created with a copy of the services, fills in a NetModule_t that
 * describes itself, and adds it through the AddModule function of the
 * services. From then on the stack calls the functions of the module and
 * frees it when the stack is destroyed.
 *
 * This is the one header of core/ that a protocol directory may include. A
 * protocol directory may not include core.h or bridge/, so adding a module and
 * sending a link frame are function pointers here.
 *
 * Every function of a module runs on the stack worker. Each is given the time
 * of the work item it is called for, so a module never reads a clock. Of the
 * functions of the services, only WakeWorker may be called from other threads.
 */

#ifndef __NETD_CORE_MODULE_H__
#define __NETD_CORE_MODULE_H__

#include "../routing/tables/address.h"
#include "../routing/output/output.h"
#include "../routing/tables/route.h"
#include "../wire/link/ethernet.h"
#include "../base/util/random.h"
#include "../base/util/timer.h"
#include "../base/util/scheduler.h"

/**
 * @brief What happened to a logical interface.
 */
enum NetInterfaceEventKind {
    // A new logical interface. It is administratively down and has no adapter
    // yet. A configuration source gives it addresses and routes here.
    NET_INTERFACE_EVENT_ADDED = 0,
    // An adapter was attached. The binding of the interface is new.
    NET_INTERFACE_EVENT_ATTACHED,
    // The adapter is gone. The interface stays, with its configuration.
    NET_INTERFACE_EVENT_DETACHED,
    // The interface is gone, with its addresses and routes.
    NET_INTERFACE_EVENT_REMOVED,
    // The attached adapter now runs and has carrier, so frames can move once
    // the interface is administratively up. Address configuration, such as
    // DHCP, starts here.
    NET_INTERFACE_EVENT_LINK_UP,
    // The attached adapter stopped running or lost its carrier. A detach
    // gives DETACHED instead, which also means that no frame can move.
    NET_INTERFACE_EVENT_LINK_DOWN
};

/**
 * @brief One change of a logical interface. Interface is a copy of the entry:
 * as it is after the change for ADDED, ATTACHED, DETACHED, LINK_UP and
 * LINK_DOWN, and as it was just before the removal for REMOVED.
 */
typedef struct NetInterfaceEvent {
    enum NetInterfaceEventKind Kind;
    NetInterface_t             Interface;
} NetInterfaceEvent_t;

/**
 * @brief What a module offers to the stack. Only Name is required. A function
 * that a module does not need is left NULL.
 */
typedef struct NetModule {
    // Used in log messages. Must stay valid.
    const char*          Name;
    // Passed to every function of the module.
    void*                Context;
    // The EtherTypes whose frames go to Receive. The list is only read while
    // the module is added, so it need not stay valid.
    const uint16_t*      EtherTypes;
    uint32_t             EtherTypeCount;
    // Called for the frames of every EtherType in EtherTypes.
    NetEthernetHandler_t Receive;
    // Called for an expired timer whose event names this module (see
    // NetTimerEvent_t.Module). The module must check that the target of the
    // event still exists.
    void                 (*OnTimer)(void* context, uint64_t now, const NetTimerEvent_t* event);
    // Called at once when an interface changes.
    void                 (*OnInterfaceEvent)(void* context, uint64_t now, const NetInterfaceEvent_t* event);
    // For a module that has work of its own, which other threads can add at
    // any time, such as the Internet socket layer. The module fills in
    // Context, HasWork and RunOne like any work source (see util/scheduler.h),
    // or leaves both functions NULL. The stack reads nothing else of it. The
    // pass gives the modules one slot, and the modules that have work take
    // turns in it, one item at a time. Work that is due at a known time uses
    // the timer queue instead.
    NetSchedulerSource_t Work;
    // Called once at the end of every pass of the worker that ran at least one
    // work item, after the last one, in the order the modules were added. It
    // is for work that is best done once for all items of a pass, such as
    // telling a socket about all the datagrams it received in the pass. TCP
    // sends its acknowledgments here, once per connection for all segments of
    // the pass. OnPassEnd must not add work that the pass would have to run.
    void                 (*OnPassEnd)(void* context, uint64_t now);
    // Called once, when the shutdown of the stack starts. The module must
    // refuse new work from then on, cancel its waits and release the packets
    // and timers it holds.
    void                 (*Quiesce)(void* context);
    // Tells if the module holds nothing any more. A module without it always
    // counts as idle. The stack can only be destroyed when every module is
    // idle.
    bool                 (*IsIdle)(void* context);
    // Frees the module. The stack calls it when it is destroyed, in the
    // reverse order of adding. A module that was added is never freed by
    // anyone else.
    void                 (*Destroy)(void* context);
} NetModule_t;

/**
 * @brief What the stack offers to a module. A module keeps a copy. Everything
 * it points at lives as long as the stack.
 */
typedef struct NetModuleServices {
    NetPacketContext_t*  Packets;
    NetInterfaceTable_t* Interfaces;
    NetRouteTable_t*     Routes;
    NetAddressTable_t*   Addresses;
    NetOutput_t*         Output;
    NetTimerQueue_t*     Timers;
    // The context of the four functions below.
    void*                CoreContext;
    // Sends one link frame on an adapter binding: an Ethernet II header and
    // the message that linkFrame names. It is for protocols that are not
    // carried in IP, such as ARP. The stack writes the frame straight into a
    // transmit slot of the adapter and copies the message, so nothing of the
    // caller is kept. packetClass must be NET_PACKET_CLASS_CONTROL. A data frame
    // needs a sender and is refused with OS_EINVALPARAMS.
    // OS_EBUSY means the adapter has no room now. OS_ENOENT
    // and OS_ENOTCONNECTED mean the binding is gone or cannot send. Nothing
    // was sent on any failure. The module is not told the transmit result.
    oserr_t              (*SendLinkFrame)(void* context, const NetBindingRef_t* binding,
                                          enum NetPacketClass packetClass,
                                          const NetEthernetMessage_t* linkFrame);
    // Adds a module to the stack. moduleOut is optional and receives the
    // number of the module, which it puts in the Module field of its timer
    // events. Returns OS_EOK, OS_EINVALPARAMS for a module without a name,
    // with EtherTypes but no Receive function, or with only one of the two
    // functions of Work, OS_EEXISTS if an EtherType has a handler, OS_EBUSY
    // if a table is full, or OS_ENOTCONNECTED if the stack is shutting down.
    // A refusal changes nothing, so the caller frees the module.
    oserr_t              (*AddModule)(void* context, const NetModule_t* module, uint32_t* moduleOut);
    // Makes the stack worker run a pass soon. A module calls it after another
    // thread added work to its Work source, because the worker may be asleep.
    // Any thread may call it. A failed wake-up is not reported, since the
    // worker also wakes up on a bounded timeout.
    void                 (*WakeWorker)(void* context);
    // Returns a 32-bit random value for ephemeral ports, transaction IDs and
    // timer jitter. Returns 0 if the stack configuration supplied no random
    // callback. Stack worker only.
    NetRandomFn_t        Random;
} NetModuleServices_t;

#endif //!__NETD_CORE_MODULE_H__
