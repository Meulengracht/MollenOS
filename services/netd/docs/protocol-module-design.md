# Protocol module interface

[Documentation index](README.md)

Status: implemented. This document describes how a protocol connects to the
stack, and why it is one interface. The types are in
[stack/core/module.h](../stack/core/module.h).

## What it replaced

Before this interface a protocol connected to the stack in six places, each
with its own rules. Building ARP, IPv4 and ICMP echo against them showed where
they did not fit.

| Need | Before | Trouble it caused |
| --- | --- | --- |
| Receive frames | `NetEthernetRegister` | Cannot be undone. A module that failed after it registered left a handler that pointed at freed memory, so the whole stack had to go. |
| Send IP packets | Hooks in `NetCoreConfig_t` | The hooks had to be known before the stack existed, and the modules need the tables of the stack. A holder object was created first and filled in later. |
| | One `Resolve`, one `Build`, one shared context | ARP and IPv4 are two modules, so the holder split the context. IPv6 would have added a switch on the address family in the same place. |
| | Wrapped by `core.c` | A call to `Resolve` passed through two functions that only forwarded it. |
| Timers | One handler for the stack | The file that connected the modules handed out the timer type numbers and forwarded each event. |
| Shutdown | `NetCoreRegisterModule` | Worked, but was a fourth call with a fourth type. |
| Send link frames | Not offered | ARP is not IP, so it cannot use the output engine, and `ipv4/` may not include `bridge/`. It got a function pointer of its own. |
| Interface changes | Nothing, then one callback | The neighbor cache was not told when an interface or its adapter went away. Old entries stayed until they timed out. |

Two more things cut across all of them.

- No function a module implements was given the time. Each module kept its
  own clock pointer and read the clock inside a handler.
- Every module was handed the same parts in its own configuration struct. The
  file that connected them read those from nine accessor functions.

## The interface

### What the stack offers: `NetModuleServices_t`

`NetCoreGetServices(core, &services)` fills in one value with everything a
module may use: the packet context, the interface, route and address tables,
the output engine and the timer queue. A module keeps a copy.

It also holds four function pointers, `SendLinkFrame`, `AddModule`,
`WakeWorker` and `Random`, with `CoreContext` as their context. They are
pointers because of the layers. A protocol directory may include `module.h`
from `core/` and nothing else from it, and nothing from `bridge/`. So it cannot
call `NetCoreAddModule` or the bridge by name. `SendLinkFrame` is for protocols
that are not carried in IP, such as ARP. The module hands over the link
addresses, the EtherType and the bytes of one message (`NetEthernetMessage_t`),
and the stack writes the frame straight into a transmit slot of the adapter.
The module is not told the transmit result of such a frame. `WakeWorker` is for
a module whose work other threads add (see below). It is the only function of
the services that any thread may call. `Random` returns a 32-bit random value
from the callback configured on the stack (or 0 if none was set), so UDP
ephemeral ports and DHCP share one stack-level random service.

### What a module is: `NetModule_t`

```c
typedef struct NetModule {
    const char*          Name;
    void*                Context;
    const uint16_t*      EtherTypes;
    uint32_t             EtherTypeCount;
    NetEthernetHandler_t Receive;
    void                 (*OnTimer)(void* context, uint64_t now,
                                    const NetTimerEvent_t* event);
    void                 (*OnInterfaceEvent)(void* context, uint64_t now,
                                             const NetInterfaceEvent_t* event);
    NetSchedulerSource_t      Work;
    void                 (*OnPassEnd)(void* context, uint64_t now);
    void                 (*Quiesce)(void* context);
    bool                 (*IsIdle)(void* context);
    void                 (*Destroy)(void* context);
} NetModule_t;
```

Only `Name` is required. A module leaves out what it does not need: IPv4 has
no timers and no part in the shutdown, and the DHCP client has no frames of
its own, since it receives through UDP.

`NetCoreAddModule(core, &module, &number)` adds a module. It checks
everything first. The one step that can be refused late is registering the
EtherTypes, and `NetEthernetRegisterAll` registers all of a list or none. A
refusal therefore changes nothing: the caller frees the module and the stack
stays usable.

Once a module is added the stack frees it, by calling `Destroy` from
`NetCoreDestroy` in the reverse order of adding. A module whose function
fails after it was added (for example setting its neighbor cache) reports the error
and is not freed by its creator. The caller then destroys the stack.

A module may have work of its own that is not a frame, a timer or an
interface event, because other threads add it. The Internet socket layer is
such a module: another thread marks a socket that has a request or data, and the
worker serves that socket later. The module fills in `Work` with `Context`,
`HasWork` and `RunOne`, like any work source (see [stack/util/scheduler.h](../stack/base/util/scheduler.h)).
The stack reads nothing else of it, and a module without work leaves both
functions `NULL`. `NetCoreAddModule` refuses a source with only one of them.
Work that is due at a known time uses the timer queue instead. After another
thread added work, the module calls `WakeWorker`, since the worker may be
asleep.

The pass has one slot for the work of all modules, after the commands and
before the received frames. One item of the slot is one item of one module.
The module that is asked first moves on after every item, so the modules that
have work take turns and one cannot starve another. The slot reads the module
table each time it runs, so a module that is added after `NetCoreCreate` gets
its work run too.

A module can also act once at the end of a pass. The worker calls
`OnPassEnd` of every module that has it, in the order the modules were added,
after the last item of every pass that ran at least one item. It has no
deadline and returns nothing. It is for work that is cheaper once for all
items of a pass than once per item. The Internet socket layer uses it to tell
each socket once about all the datagrams it received in the pass, since the
pass hands it one received frame per round.

Every part that outlives a single packet is a module, also when it receives no
frames. ICMP gets its messages from IPv4, but the output engine reports the end
of each echo reply to it. It is a module with only `IsIdle` and `Destroy`, so
the stack waits for its replies and frees it.

### Time

Every function a module implements gets `uint64_t now`: the handlers for
received frames (`NetEthernetHandler_t`, `NetIpv4Handler_t`), `OnTimer`,
`OnInterfaceEvent`, `OnPassEnd`, and the functions the output engine calls. The worker has
the time at each call site, so a module never reads a clock.

Interface events are the one place where the stack reads its clock for the
call. They are raised from the code that applies adapter states and commands,
which is not given the time of the pass.

### Timers

```c
typedef struct NetTimerEvent {
    uint32_t Module;   // number of the module that scheduled it
    uint32_t Kind;     // free for the module
    uint64_t TargetId;
    uint64_t TargetGeneration;
} NetTimerEvent_t;
```

`NetCoreAddModule` returns the number of the module. The module puts it in
the events it schedules, and the timer work source calls the `OnTimer` of that
module. An event that names no module, or a module without `OnTimer`, is
counted in `TimersUnhandled`. Modules schedule directly on the timer queue.
A part that a module holds may schedule for it. The neighbor cache of ARP puts
the number of ARP in its events (`NetNeighborCacheSetModule`), and the
`OnTimer` of ARP passes them on to `NetNeighborCacheOnTimer`.

### Sending IP packets

A protocol sends with `NetOutputSend`
([output.h](../stack/routing/output/output.h)). It names the target, a
`WriteSegment` function that appends its segment to the frame, and a completion
that runs once when the packet has ended. The call keeps nothing of the packet,
so the protocol holds no record for it either.

The output engine takes a neighbor cache, a builder and a path MTU function per
address family, at any time after it was created.

```c
oserr_t NetOutputSetNeighbors(NetOutput_t* output, enum NetAddressFamily family,
                              struct NetNeighborCache* neighbors);
oserr_t NetOutputSetBuilder(NetOutput_t* output, enum NetAddressFamily family,
                            NetOutputBuild_t build, void* context);
oserr_t NetOutputSetPathMtu(NetOutput_t* output, enum NetAddressFamily family,
                            NetOutputPathMtu_t pathMtu, void* context);
```

Each returns `OS_EEXISTS` if the family has one already. The engine picks them by
the family of the destination of a packet. A packet for a family without a
builder fails with `OS_ENOTSUPPORTED`.

ARP gives its neighbor cache to IPv4 output when it is added, and IPv4 sets the
IPv4 builder. Nothing sets a path MTU function yet. Neighbor discovery and IPv6
later do the same for `NET_FAMILY_IPV6`. The configuration of the engine only
holds the three frame functions of the bridge, which the stack sets.

Until 2026-12-23 the neighbor module set a function (`NetOutputSetResolver`), and
the engine kept a request for every packet.

### Interface events

```c
enum NetInterfaceEventKind {
    NET_INTERFACE_EVENT_ADDED,      // a new logical interface, down and without adapter
    NET_INTERFACE_EVENT_ATTACHED,   // an adapter was attached, the binding is new
    NET_INTERFACE_EVENT_DETACHED,   // the adapter is gone, the interface stays
    NET_INTERFACE_EVENT_REMOVED,    // the interface is gone, with its addresses and routes
    NET_INTERFACE_EVENT_LINK_UP,    // the adapter runs and has carrier now
    NET_INTERFACE_EVENT_LINK_DOWN   // the adapter stopped or lost its carrier
};
```

[lifecycle.c](../stack/core/lifecycle.c) raises one event from each of
the four functions that add, attach, detach and remove. The events are
delivered at once, on the worker, in the order the modules were added. A
replaced driver gives `DETACHED` and then `ATTACHED` for the same interface.

The link events come from the code that copies the adapter state and the
carrier of a lifecycle event to the binding. It reads the entry again after
the copy and raises `LINK_UP` or `LINK_DOWN` only when "the adapter runs and
has carrier" changed. A newly attached adapter starts without carrier, so its
first `LINK_UP` follows `ATTACHED`. A detach raises `DETACHED` and no
`LINK_DOWN`. The administrative state is left out, since only modules and
commands change it, and they know when they do. The check costs one read of
the interface entry per lifecycle event, and nothing per packet.

Interface configuration reaches these events through the control module
([stack/api/control/control.h](../stack/api/control/control.h)), which forwards
them to [ifconfig/](../ifconfig/ifconfig.h). On `ADDED`, `ifconfig` sets each
Ethernet adapter administratively up and starts its DHCP client, which waits
for `LINK_UP` to begin discovery. ARP has its neighbor cache
([stack/routing/output/neighbor.h](../stack/routing/output/neighbor.h)) drop
the entries of an interface on `LINK_DOWN`, `DETACHED` and `REMOVED`.

## Adding a module

[protocols.c](../runtime/protocols.c) is the one place that says which modules a
stack has. It has no state of its own.

```c
NetCoreGetServices(core, &services);
oserr = NetArpAdd(&services, &g_arpConfig, &modules.Arp);
...
oserr = NetIpv4Add(&services, &modules.Ipv4);
...
oserr = NetIcmpAdd(&services, modules.Ipv4, &g_icmpConfig, &modules.Icmp);
```

Each `Add` function creates its module, adds it through `services.AddModule`
and frees it again if that is refused. A new protocol follows the same shape:

1. Keep a copy of the services in the module.
2. Fill in a `NetModule_t` with the functions the module needs. A module whose
   work other threads add fills in `Work` and calls `services.WakeWorker` after
   such a thread added work.
3. Call `services->AddModule`. Free the module if it is refused.
4. Give the output engine the builder or the neighbor cache of the module, if it
   has one, and register with the module it receives through, if any.
5. Add a line to `NetProtocolsAdd`.

The Internet socket layer follows the same shape in `NetInetAdd`
([stack/api/inet/inet-module.h](../stack/api/inet/inet-module.h)). It hands the
module its work source, an `OnPassEnd` function and its part in the shutdown.
`NetProtocolsAdd` adds it right after TCP. TCP then quiesces first and calls
nothing of the closing sockets that the layer gives up. Until 2026-12-23 a socket
operation engine was a module of its own in front of the layer. The request slot
in each socket record replaced it
([inet-sockets-design.md](inet-sockets-design.md), section 3).

`NetProtocolsAdd` adds `NetControlAdd`
([stack/api/control/control-module.h](../stack/api/control/control-module.h))
last, after UDP, TCP and inet. Because modules quiesce in the order they
were added, UDP stops accepting new sockets before `ifconfig`'s `Quiesce` hook
closes its port 68 socket.

## What is left out

- Bind, connect and listen are not part of this. The Internet socket layer runs
  them from its work source, with the time of the work item like every other
  function of a module.
- The work source of a module has no deadline of its own, and its work does not
  end a pass early. Timed work goes through the timer queue. Nothing needs more
  than that.
- A module cannot be removed from a running stack, and `NetEthernetRegister`
  still cannot be undone. Nothing needs that.
