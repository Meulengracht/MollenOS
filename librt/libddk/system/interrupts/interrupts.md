# Interrupt API boundaries

Device interrupts are initialized, allocated, configured with handlers and
resources, enabled, disabled and destroyed in that order. Allocation leaves
delivery disabled. Disable waits for handlers to finish and releases their
mappings. The reservation stays available for a later Enable.

Destroy releases the bus driver's reservation before the kernel reservation.
If cleanup fails, keep the remaining resources and retry cleanup.
After an ordinary failed Disable, Enable completes the stop before binding
again. This also applies to manual and PCI INTx lines that have no bus driver.
Once Destroy starts, finish destruction and allocate again before changing
handlers or enabling the object. This applies to every source kind.

## Implementation and state rules

`interrupt.c` manages allocation storage, handler and resource configuration,
and the shared enable/disable/destroy sequence. `pci.c` handles PCI capability
queries, mode selection and fallback, vector negotiation, message programming
and requests to the PCI bus driver. Its public entry points use the same
allocator and cleanup sequence.

The internal interface is declared in `private.h`, which is not installed.
Requests to a bus driver use the bus-neutral `enum __InterruptBusRequest` and
are translated into PCI or platform ioctl requests at this interface. PCI
strategy constants are declared in `types/interrupt-pci.h` so drivers and bus
drivers can use them without adding PCI capabilities to the common interrupt
types.

`struct DeviceInterruptState` keeps three separate states. Only the shared
enable/disable/destroy code updates them.

- `Phase` (`Preparing`, `Ready`, `Destroying`) says where the allocation is in
  its life. Destroying cannot return to Ready. A successful Disable does not
  undo Destroy.
- `BusReservation` (`None`, `Held`) says whether the bus driver holds, or may
  hold, a reservation. It is set to Held before the reserve request is sent. If
  a bus driver reply is lost, the reservation stays Held until a release is
  confirmed.
- `Delivery` says how far delivery is set up and whether a stop still has to
  finish.

| Delivery | Handlers bound in the kernel | Kernel delivers | Stop still needed |
|---|---|---|---|
| `Stopped` | no | no | no |
| `StopPending` | no | no | yes |
| `Bound` | yes, or partly after a failed bind | no | yes |
| `KernelEnabled` | yes | yes | yes |
| `Enabled` | yes | yes | no |

The delivery state follows these rules:

- Enable moves to Bound before the first call that binds a handler, so a failed
  bind is always followed by a kernel stop.
- Enable moves to KernelEnabled once the kernel has enabled delivery, and to
  Enabled only after the bus driver has confirmed its side.
- Disable leaves Stopped and Enabled before it sends its first request. A failed
  stop therefore never looks like a finished stop or like confirmed delivery.
- The kernel-stop helper is the only code that returns to Stopped, and only
  after the kernel has stopped delivery and unbound every handler. On failure
  the state is kept so the stop can be tried again.
- Handlers and resources of a Ready object can only be changed in Stopped. This
  also applies when a bus driver stop failed before any handler was bound
  (StopPending).
- An object in Destroying can still be in any delivery state, and can still
  hold a bus reservation.

Fault-injection tests check these rules in release builds. Callers must
serialize operations on each object and treat the public result fields as
read-only.

## Driver API

`ddk/interrupts/interrupt.h` declares the lifecycle functions and common
allocation results. `Kind` describes the kernel resource. It does not describe
a PCI capability. Drivers must not modify `Kind`, `Count`, `Vectors` or `State`
directly.

For platform devices, select a firmware interrupt index before allocating:

```c
DeviceInterruptInitialize(&interrupt, device);
status = DeviceInterruptSelectSource(&interrupt, sourceIndex);
if (status != OS_EOK) {
    return status;
}
status = DeviceInterruptAllocate(&interrupt, 1, 1, &count);
```

Each selected platform source uses one object and one vector. When setting
handlers and resources, use vector index zero regardless of the firmware source
index. The bus driver can deliver the source as a fixed line or translate it
into a message. Native GIC and RP1 child devices use the same selection process.
If the device requires preparation, complete it before allocation.

For manual line objects initialized with a null device, configure `Line`
explicitly as before. These objects use neither a bus driver lease nor a firmware
source list.

## One-shot lines

Some devices can't be silenced in a fast handler. Their cause is cleared by
a bus transaction, an I2C read or an SPMI command, which can't run in
interrupt context. For a level line of such a device, set
`INTERRUPT_ONESHOT` in `Flags` before `DeviceInterruptAllocate`. The kernel
then masks the line at the interrupt controller each time it fires, before
the fast handler runs. When the handler answers `IRQSTATUS_HANDLED`, the line
stays masked. The driver's thread wakes on its event, silences the device for
as long as it needs, and then calls `DeviceInterruptAcknowledge`. That
unmasks the line. A cause that is still there fires the line again at once.
When no handler answers handled, the kernel unmasks the line again before the
EOI. The design is docs/interrupt-oneshot-design.md.

```c
DeviceInterruptInitialize(&interrupt, device);
interrupt.Flags = INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE;
status = DeviceInterruptAllocate(&interrupt, 1, 1, &count);
...
status = DeviceInterruptSetDescriptor(&interrupt, 0, eventDescriptor);
...
status = DeviceInterruptEnable(&interrupt);

// In the driver's thread, for each event:
//   read the event, silence the device, then
status = DeviceInterruptAcknowledge(&interrupt);
```

The rules:

- Only a level line of a native interrupt controller can be one-shot: a GIC
  SPI or extended SPI, an I/O APIC pin, or a legacy PIC line in level mode.
  Allocation refuses edge lines and PPIs (`OS_ENOTSUPPORTED`), lines of a
  cascade controller such as the Raspberry Pi's L2 blocks
  (`OS_ENOTSUPPORTED`) and messages (`OS_EINVALPARAMS`). A message never
  fires again on its own, so it needs no hold. A PCI driver must ask for INTx
  only, with `DeviceInterruptAllocatePci`.
- Every user of a line must agree. A reservation that differs from the first
  one in `INTERRUPT_ONESHOT` gets `OS_EBUSY`. While one driver holds a shared
  line, no other device on it is served.
- With both `INTERRUPT_ONESHOT` and `INTERRUPT_EXCLUSIVE`, the fast handler
  may be left unset. The kernel then runs a handler of its own, which
  signals the vector's event and answers handled. The vector must have an
  event (`DeviceInterruptSetDescriptor`) and no I/O or memory resource.
  Nothing of the driver is mapped into the kernel for it. The driver learns
  only that its event was signalled.
- `DeviceInterruptAcknowledge` answers `OS_EOK` also when nothing was held,
  for example after a delivery that no handler answered handled. It answers
  `OS_EBUSY` when delivery is not enabled. Don't retry that in a loop: the
  object is being stopped, or its enable has not returned yet. A line can fire
  before `DeviceInterruptEnable` returns, so a thread that waits for the event
  must let that call finish before it acknowledges. Serialize it with the other calls on the object,
  as for every call here. The kernel can't tell a late acknowledge from an
  enable, so an acknowledge from another thread after a disable would turn
  the kernel's delivery on again.
- A line that is never acknowledged stays masked while the driver lives. A
  disable, a destroy or the end of the driver's process ends the hold.
- The acknowledge is the system call `ArchIrqStateEnable` (row 19) for the
  enabled group. It takes no part in the group's other operations, so
  deviced asking for the group's status at that moment does not make it wait.

## PCI policy

PCI-aware drivers include `ddk/interrupts/pci.h` and call
`DeviceInterruptAllocatePci` with the modes they can configure. The generic
allocator accepts all PCI modes by default. Both entry points return the same
object and use the same enable/disable/destroy implementation.

Modes are tried in MSI-X, MSI, INTx order. MSI-X negotiates the vector count.
MSI and INTx require a minimum of one and reserve exactly one vector. Fallback
is allowed only when a capability is absent or the kernel runs out of resources.
Return bus driver reservation conflicts, configuration failures and transport
failures without trying another mode.
`DeviceInterruptGetPciMode` reports the selected PCI capability for drivers that
configure queue or cause routing. It returns zero for platform sources and
objects with no allocation.

Each kernel request specifies one resource kind. PCI preference and fallback
are handled outside the kernel. Message allocation is independent of the
source, which may use MSI, MSI-X or platform translation. Legacy line allocation
keeps PCI pin and firmware routing. Fixed-line allocation requires an exact
controller match. The architecture decides which lines can be fixed. On AArch64
these are the shared peripheral interrupts of the GIC. A controller that counts its
lines from 0, such as a Broadcom L2 controller, can fix all of its lines. On x86
they are the lines with an interrupt vector of their own, 0 to 95. An x86 request
names the line as firmware does, and the kernel applies a MADT interrupt source
override when it reserves the line. An override that moves the line to another
I/O APIC is refused, as the controller no longer matches.

## Bus API and wire requests

`ddk/interrupts/bus.h` declares privileged resolution, attachment and completion
operations. Each of them requires the `interrupt-host` capability, which only
deviced holds. A driver with `interrupt-control` can allocate, bind, enable,
disable and release its own groups, but cannot call these. Message-controller
resolution accepts a platform message fabric, a PCI host or a PCI function
identity. For a PCI function, the first resolution may make the kernel create
the function's controller (a GICv3 ITS device record), and later ones return
the same ID. Line-source resolution uses a separate versioned identity with
explicit firmware-controller and line fields. For an ACPI line it also returns
the `INTERRUPT_ACPICONFORM_*` flags that the line will have. On x86 their trigger
and polarity can differ from the ones in the ACPI descriptor. The bus hands the
returned flags to the driver and attaches the line with them. For a Device Tree
line they are 0. These operations reserve no
vectors, grant no device access and do not make userspace responsible for the
controller's lifetime.

Platform bus drivers use `DeviceInterruptSourceQuery` to describe one firmware
source and `DeviceInterruptSourceRequest` to reserve, enable, disable or release
it. Reserve selects the firmware index. Subsequent requests select the
allocation lease. There is no platform `Program` request.

RP1 gets the trusted message from the kernel attachment and programs it with
delivery masked before reserve succeeds. Its PCI table and upstream completion
stay private to the bus driver. Native fixed-line bus drivers attach a device
setup lease without a message or completion callback.

Native bus drivers track confirmed attachments separately from leases kept
after an uncertain attach or rollback. If a later request is rejected because
the process does not control the group or the kind is unsupported, an
unconfirmed lease can be cleared. A confirmed attachment must remain intact.

The kernel disable syscall stops dispatch, waits for handlers and unmaps their
resources under one group update. If any step fails, binding and enabling remain
blocked until cleanup succeeds. Before calling it, the bus driver must stop
hardware delivery. Serializing the kernel operations does not stop the device.

Allocation and binding use separate syscalls so a mapping failure always leaves
a handle for cleanup. Completion creation and binding have the same requirement.
Bus attachment, enabled-state verification and closure operate on a child's
group, not the caller's group. No call cleans up after a process that ended.
The kernel does that itself before it frees the process's pages: it releases
the groups of a driver, and when a bus process ends, it disables every group
attached to that bus, removes the bus callbacks and closes the attachment.
Message queries are used for PCI programming, the RP1 upstream reservation and
diagnostic drivers. Keeping these calls separate makes the resource lifetime
and cleanup requirements explicit.

PCI query and control structures are declared in `ddk/types/interrupt-pci.h` and
contain only PCI capability and programming data. Common resource values are
in `os/types/interrupt.h`. Syscall group requests are in `interrupt_group.h`,
bus driver firmware identities in `interrupt_controller.h`, and platform source
requests in `interrupt-source.h`. The common values do not include driver
lifecycle declarations.

## Migration and compatibility

Rebuild the kernel, libddk, deviced and drivers together. The source API and
experimental wire ABI have changed. Previous formats are unsupported.

- Generic `DeviceInterruptAllocate` no longer takes a PCI strategy argument.
  Explicit PCI callers pass that argument to `DeviceInterruptAllocatePci`.
- Replace reads of `DeviceInterrupt.Strategy` with `DeviceInterruptGetPciMode`
  when configuring PCI hardware, or `Kind` when inspecting the resource type.
- Resolve controllers with `DeviceInterruptMessageControllerResolve` (syscall 30)
  or `DeviceInterruptLineSourceResolve` (syscall 21). Line sources are no longer
  encoded through a message identity's reserved field. `syscalls.table` in the
  repository root has the current number of every call.
- The separate unbind syscall has been removed. The disable syscall (20) stops
  dispatch, waits for handlers and unmaps their resources under one group update.
  Rebuild all userspace against these wrappers. Binaries using the previous slot
  assignments are incompatible.
- Group requests contain a resource kind and one controller ID. They have no PCI
  strategy mask or optional line-validation switch. Results contain handle,
  count and kind. Retrieve message payloads by indexed query.
- PCI support is 16 bytes. Platform source queries are 24 bytes and lease
  requests are 12 bytes. Group requests/results are 32/12 bytes. Compile-time
  assertions check these layouts on i386, amd64 and ARM64.

Cleanup requirements are unchanged. A failed operation may leave resources
reserved. If an enable result is uncertain, stop delivery before unmapping
handlers. Once a bus attachment is closed, a delayed reserve request cannot
reopen it.
