# Kernel interrupts

Here lives the part of interrupt handling that is the same on every
architecture: who has reserved which interrupt, which handler runs when one
arrives, and how a handler is taken away again without a CPU still running it.
The code that talks to an interrupt controller chip stays in `kernel/arch/`.

| Location | Responsibility |
| --- | --- |
| `init.c` | `SystemInterruptsInitialize`, the one start-up call. |
| `resources/` | Checks, maps and unmaps what a driver's fast handler needs: its code page, its I/O ranges, its memory and its event. |
| `controller/` | The list of interrupt controllers. `line.c` holds controllers that own lines, `message.c` holds controllers that hand out messages (MSI and MSI-X), and `routing.c` calls the operations of a controller for one reservation. |
| `bus_handler/` | Bus handlers: callbacks of a bus driver that run after a device's handler. |
| `core/` | The interrupt table (`table.c`), the choice of a table slot (`select.c`), reserve, bind, enable and release (`lifecycle.c`), the walk over the handlers when an interrupt arrives (`dispatch.c`), one-shot lines (`oneshot.c`) and the function table that fast handlers get (`fast_table.c`). |
| `group/` | Interrupt groups, which is what drivers use through system calls (`group.c`), the attachment of a group to its bus (`bus.c`) and the cleanup after a process ended (`reap.c`). |

The folders build as libraries that depend on each other in one direction:
`group` uses `core`, `core` uses `bus_handler` and `controller`, and
`bus_handler` uses `resources`. A folder never calls one above it. A folder
with several files has an `internal.h` for them, and a folder that others call
has an `include/interrupts/` header for the folders above it (with `_internal.h` suffixes where a name would match a public header). The headers for the rest of the kernel are in
`kernel/include/interrupts/`, and the hooks that an architecture must provide
are in `kernel/include/arch/interrupts.h`.

## The objects

**Controller.** A line controller owns a range of system lines and gives the
operations to enable, disable and (for one-shot lines) mask a line. The GIC,
an x86 I/O APIC, the x86 PIC and a second-level controller such as the Broadcom
L2 block are all line controllers. One that has a `Resolve` operation picks the
table slot of its lines itself and has line numbers of its own, counted from 0.
A message controller hands out messages, each with the address and value a
device writes. Controllers are created during boot and live until shutdown.
`kernel/include/interrupts/controller.h` documents every operation.

**Table slot.** The interrupt table has one slot per interrupt number that a
CPU can receive (a vector on x86, a GIC ID on AArch64). A slot holds the list
of reservations that share it, a count of them (the penalty), and the state of
a one-shot line.

**Reservation.** One handler on one slot (`SystemInterrupt_t`, private to
`core/`). Its ID has the slot number in the low 16 bits and a running number
above it. A reservation is reserved, then bound to a handler, then enabled.
The kernel's own devices use reservations directly
(`InterruptRegister`).

**Group.** The interrupts of one driver for one device: one line, or a set of
messages. A group handle has `INTERRUPT_GROUP_TAG` in its low 16 bits, so it
can never be taken for a reservation ID. Every interrupt system call names a
group. The shared `Enabled` flag of a group keeps all of its handlers silent
until every vector is ready.

**Bus handler.** Some buses must acknowledge an interrupt themselves after the
device handler ran, for example a PCI host with its own MSI block. The bus
driver creates a bus handler, and attaches it to the group of the device
driver. Dispatch then calls it after the device handler, in the same walk.

## From reservation to interrupt

1. Reserve. For a line or a software interrupt, `InterruptSelectRoute` picks
   the slot: a fixed one, the least loaded of a list, or the least loaded
   software slot. `InterruptControllerResolve` then asks the controller, or the
   architecture, for the slot of that one line. A message gets its slot from
   its controller. The reservation is linked into the slot, disabled.
2. Bind. `InterruptBind` maps the driver's handler code and resources into the
   kernel (`resources/`) and stores what dispatch will call. A kernel handler
   needs no mapping.
3. Enable. The first enabled reservation of a slot turns the line on at its
   controller, and the last disable turns it off.
4. Dispatch. The architecture entry calls `InterruptHandle` with the slot
   number. Dispatch walks the reservations of the slot, calls each enabled
   handler until one answers handled, and calls the bus handler after each
   device handler. Then `ArchInterruptAcknowledge` sends the EOI. It is called
   for every interrupt, also when the slot is empty.
5. Take away. A disable clears `Enabled` and waits until no CPU still runs the
   handler. Only then are mappings removed. A released reservation leaves the
   slot list, goes on the retired list, and is freed once no walk can still
   see it.

A one-shot line is masked at its controller before its handlers run, and stays
masked after one of them answered handled, until the driver acknowledges it.
`docs/interrupt-oneshot-design.md` has the rules.

## Locks and waits

| What | Kind | Guards |
| --- | --- | --- |
| `g_interruptTableLock` | Spinlock, interrupts off | Slot lists, penalties, the retired list, the `Updating` mark of a reservation, changes of a one-shot hold. |
| `Updating` of a reservation | Mark, answers `OS_EBUSY` | One bind, enable, unbind or release at a time, also while the table lock is dropped to map memory or to wait. |
| Group mutex (`Lock`) | Kernel mutex, the caller waits | One operation per group at a time. |
| `g_groupLock` | Spinlock | The group list, and of each group the count of threads that use it, whether it was released, and changes of its vector IDs. |
| `g_busHandlersLock` | Spinlock | The list of bus handlers, their reference counts and their `Updating` marks. |
| `g_controllerLock` | Spinlock | The controller list. |
| Walk counters (`CpuInterruptWalks_t`) | Two atomics per CPU | Nothing is locked. They let cleanup wait for running handlers. |

The order is always: group mutex, then the mark of a reservation, then the
table lock, then a controller operation with whatever lock the architecture
takes inside it. A spinlock is never held while a mutex is taken or while
anything waits. No thread holds the mutexes of two groups. Controller
operations run with the table lock held and interrupts off, so they must
never wait and never call back into this layer.

Dispatch takes no lock at all. Each CPU counts the walks it is in (`Depth`)
and how often it finished one (`Finished`). A walk adds to `Depth` before it
loads a table pointer, and code that changes the table stores its change
before it reads the counters, so at least one side sees the other. After a
change, each CPU only has to be seen once outside a walk that began before it.
A CPU that was stopped for good never leaves its last walk. It uses no entry
any more, so the wait skips it (`CpuStateShutdown`).
`core/internal.h` has the full argument. `__SynchronizeInterrupts` is the
waiting side and must never run in an interrupt handler. `InterruptReclaimRetired`
is the side that never waits.

A group that is released while another thread waits for its mutex stays
allocated until that thread has looked at it. The waiting thread then gets
`OS_ENOENT`, and the last thread frees the group.

## Who may call what

- An interrupt handler may call `InterruptHandleDirect` (a parent handler that
  dispatches a child interrupt) and the function table it was given. A kernel
  handler may also unregister itself. The calls that reserve, bind, enable,
  disable or release refuse interrupt context, as they may wait.
- A process reaches only its own groups. The group calls take an
  `InterruptGroupCaller_t`, and the system calls in `kernel/api/priv.c` pass
  `InterruptGroupCallerProcess`. A bus driver works on the group of another
  process, and names the driver and the device, which are checked against the
  attachment.
- The acknowledge of a one-shot line takes neither the group mutex nor a
  mark, so it never waits behind another operation.

## When a process ends

`InterruptReleaseProcess` runs before the page frames of the process are
freed, as handlers run from kernel mappings of those pages. It releases the
groups of the process, closes the attachment of every group that used the
process as its bus, and then frees its bus handlers. A message slot that a
late write of the device could still reach stays reserved until reboot,
unless its controller drops such writes (`InterruptMessageLateWrites_t`).

## What an architecture provides

The hooks in `kernel/include/arch/interrupts.h`: set up the controllers
(`ArchInterruptInitialize`), turn one line into its table slot
(`ArchInterruptTranslateLine`), name the slots for software interrupts
(`ArchInterruptGetSoftwareRange`), say which lines firmware may fix to a
device (`ArchInterruptValidateFixedLine`, `ArchInterruptResolveGsiv`), send
the EOI (`ArchInterruptAcknowledge`) and interrupt another CPU
(`ArchProcessorSendInterrupt`). Everything about one controller chip goes
through the operations it registered with `InterruptControllerCreate` or
`InterruptMessageControllerCreate`. No file in this folder holds controller
code.

## Tests

The host suites build these sources directly and break each rule in a copy to
show that a test catches it: `testing/interrupt_registration_test.sh`,
`testing/interrupt_table_test.py`, `testing/interrupt_group_lock_test.py`
(threads on one group) and `testing/interrupt_walk_test.py` (CPUs in walks
against cleanup). `testing/interrupt_architecture_test.sh` compiles the layer
for every architecture. `AGENTS.md` lists which suites and boots a change to
each part needs.
