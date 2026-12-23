# V3D extension

`graphics-v3d` lets a client of the graphics service ask which V3D GPU it has
and submit V3D command list jobs. V3D is the GPU of the Raspberry Pi 4 (V3D
4.2) and the Raspberry Pi 5 (V3D 7.1). The contract is
[graphics_v3d.gr](../../../protocols/contracts/graphics_v3d.gr), version 1.

The library checks everything that can be checked without the GPU, and turns a
submission into one job of the common core. It does not program the GPU. A
hardware backend does that, behind a small table of callbacks. The backend of
the Raspberry Pi 4 and 5 is the library `graphics-v3d-hardware` in
`hardware/` (see "The hardware library" below). The host harness drives the
extension through a test double, and the hardware library through a register
model (see [the harness](../../../testing/graphics/README.md)).

## Code boundaries

| File | Responsibility |
| --- | --- |
| `include/graphics/v3d_hardware.h` | The hardware interface: identity registers, the checked job, the callbacks, the job forms. |
| `include/graphics/v3d.h` | The extension: creation, describe, submit, the service features. |
| `include/graphics/v3d_protocol.h` | Attaching the extension to the protocol of a service. |
| `extension.c` | Creation, the identity read at creation, and describe. |
| `command_list.c` | The rules for command lists, tile ranges and access modes, and the GPU addresses. |
| `key.c` | The retry key of a command list job. |
| `submit.c` | Submission: checks, the dependency list, and Prepare. |
| `requests.c` | The request handlers: wire conversion and the version check. |

`graphics-v3d` links `graphics-common`. `graphics-common` does not link it and
knows nothing of it, apart from the table of request handlers in
`graphics/protocol_v3d.h`.

## Module integration

A module for V3D hardware does this, in this order:

1. Create the core with `GraphicsServiceCreate`, with `Backend` set to
   `GraphicsBackendV3d`, and with the backend's own context, storage, job and
   GPU memory callbacks. Set `MaxJobAccesses` to at least 6. A session job
   names up to six mappings, one for each list position and tile range, and
   the core counts them against that limit.
2. Create the extension with `GraphicsV3dCreate`. It reads the identity
   registers once, through `ReadIdentity`, so the GPU must be powered.
3. Attach the common protocol with `GraphicsProtocolAttach`, then the
   extension with `GraphicsV3dProtocolAttach`. From then on `get_device`
   reports extension version 1, and V3D requests reach the library.
4. At shutdown, detach the extension (`GraphicsV3dProtocolDetach`) and the
   common protocol, destroy the core, and then free the extension with
   `GraphicsV3dDestroy`.

A service without the extension keeps the answers of earlier versions. It
reports extension version 0, and answers both V3D operations with
`OS_ENOTSUPPORTED` after it has checked the session. Attaching fails with
`OS_EINVALPARAMS` on a core of another backend kind, so the device
description never reports a V3D extension on a test or Adreno core.

## How the seam to graphics-common works

graphics-common registers the `graphics_v3d` protocol together with the common
one, because the generated invocation callbacks are fixed symbols and only one
library can define them. Each V3D request is decoded there, and the caller is
authenticated there. Then graphics-common looks for an attached handler table
(`struct GraphicsV3dHandlers`). Without one, it answers as a service without
the extension. With one, it calls the handler and sends the reply with the
status the handler returns. On any error it sends an empty reply, whatever the
handler wrote.

`GraphicsV3dProtocolAttach` passes this library's handler table and the
extension to `GraphicsProtocolAttachV3d`. The table holds the version that
`get_device` reports.

## The hardware interface

`struct GraphicsV3dHardware` holds the callbacks, the device and the job forms
the hardware can run (`enum GraphicsV3dJobForms`). The forms are a fact of the
hardware, so they are a value and not a callback. A zeroed structure offers
list jobs only, the form that is always safe. A session job names no buffers,
so nothing can do cache work for each buffer it uses. Hardware may offer
session jobs only when no buffer needs such work: the GPU sees the CPU cache,
or every CPU mapping of a GPU buffer is uncached. The hardware library below
offers both forms for that second reason.

`struct GraphicsV3dHardwareOps` has two callbacks. Both run on the serialized
executor of the core, and neither may call back into the core.

`ReadIdentity(device, identityOut)` returns the seven identity registers as the
GPU reports them. The library calls it once, at creation, and keeps the
answer. A failure stops the creation and is logged.

`PrepareCommandList(device, resources, job, preparedOut)` builds the backend's
record of one job. It is called during admission, after every check below has
passed. `resources` holds the backend context and the job's accesses in the
client's order, each with its storage, size, mode, GPU address and backend
mapping state. For a session job it holds instead the mappings that the lists
and the tile ranges name, each once, in the order binning start, binning end,
rendering start, rendering end, tile allocation, tile state, all with mode
Write. The job may also reach every other live mapping of the session. `job` holds the GPU addresses, ready for the registers: CT0CA
and CT0EA for the start and end of the binning list, CT1CA and CT1EA for the
rendering list, QMA and QMS for the tile allocation, and QTS for the tile
state. Both are valid only during the call.

Prepare may assume:

- the rendering list is there, and the binning list and the tile ranges are
  there together or not at all,
- the first and the last command of each list, and each tile range, lie
  inside mappings of the job, with access modes that allow what the GPU does
  there, or for a session job inside live mappings of the session,
- every address and every end fits in 32 bits.

Prepare must:

- copy what it needs, and touch neither the GPU nor the storage,
- leave `preparedOut` unchanged and release its partial work on failure.

The job it returns then runs through the backend's `GraphicsJobOps` (Start,
Poll, Destroy), like every other job. The core may still reject the job after
Prepare succeeded, and then calls `Destroy` on it. So the core's job callbacks
must be those of the same backend.

## What a describe answers

`describe_gpu` returns the identity registers and a set of service features.
The registers are hardware facts. The service passes them on unchanged, and
Mesa decodes them itself in `v3d_get_device_info`. The features say what the
service implements, which is less than the GPU can do. Version 1 sets
`GRAPHICS_V3D_FEATURE_COMMAND_LISTS`, and `GRAPHICS_V3D_FEATURE_SESSION_JOBS`
(bit 9) when the hardware offers session jobs. Bit 9 is no DRM parameter. It
tells that `submit_cl` takes the session job flag. Without it, a `submit_cl`
with the flag gets `OS_EINVALPARAMS` before anything is taken, like any other
flag the service does not define. Mesa's device layer sends list jobs when
the bit is clear. The other bits answer the
`DRM_V3D_PARAM_SUPPORTS_*` questions and stay clear: texture formatting jobs,
compute jobs, the cache flush flag, performance counters, multiple sync
objects, CPU jobs, super pages and reset counters. The contract lists where
Mesa reads each field.

## Rules for a command list job

A submission names one context, a list of accesses, two dependency lists, two
command lists and two tile ranges.

A command list is given by where it starts and where it ends, as in the DRM
structure. The GPU reads commands from the start until it reaches the end, and
follows the branches in the list on the way. Mesa branches into a new buffer
when a list grows (`v3d_cl_ensure_space_with_branch`), so the start and the end
may lie in different mappings, and the bytes between them are not one range.
Each position names a mapping and an offset into it. The end names the mapping
that holds the last command, and the offset just after it.

The library checks these rules before admission, without a lookup:

1. The session belongs to the caller. This comes first, so a caller without
   the session learns nothing about its command.
2. Flags is zero. `GRAPHICS_V3D_FLAG_SESSION_JOB` makes a session job instead,
   see below. No other flag is defined.
3. Every access names a mapping. The GPU reaches memory only through mappings,
   so each access has a GPU address in Prepare.
4. A list has both positions or neither. An absent position and an absent
   tile range are all zero.
5. The rendering list is there. The tile allocation and the tile state are
   there exactly when the binning list is, because only the binner uses them.
6. The offset of an end is at least 1, so the last command lies in the end's
   mapping. When the start and the end name the same mapping, the end lies
   after the start.
7. The first command, the last command and each tile range name a mapping
   that an access of the job names too, with a mode that allows the GPU's use:
   - The GPU reads the command lists, so they need Read or Write. Overwrite is
     refused: an overwrite ignores a failed earlier writer, so the GPU could
     run commands that were lost.
   - The GPU writes the tile ranges, so they need Write. Read cannot write.
     Overwrite promises that the job replaces every byte of the buffer, which
     the service cannot check for these ranges.
   Several accesses may name the same mapping. One that allows the use is
   enough.
8. The two dependency lists hold at most 16 entries together, the most any
   service allows. The core then checks its own limit.

After the core has resolved the references, Prepare checks two more rules:

9. The first command, the last command and each tile range lie inside their
   mappings.
10. Every address and every end is at most 0xFFFFFFFF. V3D takes 32-bit GPU
    addresses, and the end of a command list is the first address after it.

A broken rule gives `OS_EINVALPARAMS`. A rejected job uses no request ID and
leaves nothing behind.

## Session jobs

With `GRAPHICS_V3D_FLAG_SESSION_JOB` in Flags the job is a session job of the
common core (see [the service notes](../README.md), "Session jobs"). It names
no accesses and counts as a writer of every live mapping of the session. A
client that would otherwise list hundreds of buffers sends this form.

Rules 1, 2, 4, 5, 6, 8, 9 and 10 hold as above. Rules 3 and 7 change:

3. The access list is empty. A session job together with an explicit list,
   for buffers shared with other sessions, may come in a later version.
7. The first command, the last command and each tile range name a mapping.
   The core checks that each named reference is a mapping and live. Every mode is allowed,
   because the job counts as a writer of everything it uses.

The library hands the core the mappings these places name, each once, in the
order of rule 7. The core resolves them for Prepare and counts them against
`MaxJobAccesses`. A mapping that no longer resolves gives `OS_ENOENT`, as in a
list job. The GPU addresses reach the hardware exactly as for a list job.

The service takes no CPU or device access step for the buffers a session job
does not name. The hardware library below begins device uses only on the
mappings of rule 7, as it does for the named mappings of a list job. Nothing
does cache work for the other buffers, which is why a backend offers session
jobs only on storage that needs none (see "The hardware interface"). The
client keeps its own CPU access apart from the GPU: it waits for the job
before it reads what the job wrote, and it writes nothing the job may read
while the job may run. It may write other buffers of the session meanwhile,
for example the lists of its next job.

Two barriers are not done yet and belong to the client, because they must run
on the core that wrote or reads: a store barrier after its last write and
before `submit_cl`, so its writes to uncached memory have reached memory when
the GPU starts, and a read barrier after the wait, so no read of a buffer is
made before the end of the job was seen. Mesa's device layer and the board
test program do not make them yet.

The library does not read the command lists. Addresses inside them, such as
branches, shader records, textures and render targets, are not checked. A
client must name every buffer they reach in the access list, so the job is
ordered against other users of those buffers. Only the GPU page tables of the
backend can keep the GPU inside the job's mappings. The library also does not
check that a list leaves room for the GPU's command read-ahead (256 bytes on
V3D 4.2, 1024 on 7.1) before the end of its mapping. Mesa leaves that room
itself.

## Message size

Both ends of a graphics connection on Vali use Gracht's default message size
of 2048 bytes, header included. The Mesa transport and the module server in
`librt/libcrt/module.c` keep that default, and a client cannot encode a larger
request. The kernel IPC link adds no smaller limit: a message must fit the
receiver's 16 KiB IPC buffer. The largest `submit_cl` any service accepts,
with 64 accesses and 16 dependencies, encodes to 1772 bytes. The harness test
`graphics-v3d-extension-message-size` checks this, so a larger contract or a
smaller limit fails a test.

## One job, two dependency lists

The DRM structure has two input sync points: one before binning, one before
rendering. The contract keeps them as two lists, so a later version can wait
for each one at its own stage. This version joins them into the job's one
dependency list, binning first, and the job waits for both before it starts.
That is stronger ordering than DRM asks for, which requirement R14 allows. A
completion in both lists is kept twice, which only costs a second fence
reference.

## The retry key

The common core compares a key of `GRAPHICS_JOB_KEY_BYTES` (168) bytes to tell
an identical retry from a changed one. It compares the context, the accesses
and the joined dependency list itself. The key covers the rest, written in
little-endian byte order:

| Bytes | Field |
| --- | --- |
| 0 to 95 | Start and end of the binning list, then of the rendering list, 24 bytes each: mapping slot (4), generation (8), type (4), offset (8). |
| 96 to 159 | The tile allocation and the tile state, 32 bytes each: the mapping as above, offset (8), length (8). |
| 160 to 163 | The number of binning dependencies, which tells where the binning list ends in the joined list. |
| 164 to 167 | Flags, so a retry in the other form changes the key. |

The key holds the real bytes of the command, never a hash, so two different
commands can never have the same key. The core's key grew from 32 to 168 bytes
for this. All extensions follow the same rule, and the test extension still
writes its small commands at the start of the key and leaves the rest zero.
`key.c` checks at compile time that the 168 bytes fit.

The core also compares the form itself. A retry in the other form that keeps
the rules of its own form gets `OS_EPROTOCOL`.

A retry that breaks one of rules 1 to 8 gets `OS_EINVALPARAMS` instead of
`OS_EPROTOCOL`, because those rules are checked before the core looks for an
earlier job.

## The hardware library

`hardware/` holds `graphics-v3d-hardware`, the backend of V3D 4.2 (BCM2711)
and V3D 7.1 (BCM2712). The design is in
[docs/graphics-v3d-module-design.md](../../../docs/graphics-v3d-module-design.md),
sections 5 and 6. The library reaches the hardware only through DDK calls:
`DeviceIoRead` and `DeviceIoWrite` on the register blocks the module mapped,
and the DMA calls on the DMA context the module opened. It never maps
registers, opens interrupts, changes the device stage or sleeps. Everything
that takes time is a step of a state machine, and every call that can start
or check a wait takes the time from its caller.

| File | Duty |
| --- | --- |
| `include/graphics/v3d_registers.h` | Register offsets and bits, and the acknowledge rule for the module's interrupt handler. |
| `include/graphics/v3d_backend.h` | The entry points of the module, the variant table, the setup, and which entry point may be called from where. |
| `variant.c` | What differs between 4.2 and 7.1, and the steps of the 7.1 sms block. |
| `mmu.c` | Page table entries, the programming after each power on, the MMU flush state machine, the fault report. |
| `address_space.c` | GPU addresses: one bit for each 128 KiB granule, first fit, granule 0 never handed out. |
| `memory.c` | Bind and Unbind. Unbind answers `OS_EBUSY` until the flush that removes its entries has finished. The Create callback of buffer storage, which creates each buffer through the backend's DMA context (`GraphicsShmDeviceStorageCreate`). |
| `overflow.c` | 64 overflow chunks of 256 KiB for the binner, in one SHM buffer with one kept DMA use. |
| `queue.c` | The job record pool, the one queue, the job steps, Start, Poll and Destroy. |
| `reset.c` | The hang check every 500 ms, the reset steps, and the Failed state after three failed resets. |
| `backend.c` | Creation, teardown, the interrupt and timer entry points, Advance, ReadIdentity, trivial contexts. |

The GPU is not cache coherent with the CPU. The library creates the storage
of every buffer through its DMA context, so the kernel makes every CPU
mapping of it uncached and the device uses of a job do no cache work. They
still order the accesses and keep CPU access out while the GPU may use a
buffer. Because no buffer needs cache work, both variants offer list jobs and
session jobs. For the same reason a client needs no CPU access calls on its
views, so the storage states `GraphicsClientViewAccessCallsNotNeeded` and the
service reports feature bit 3 of the device description (see the graphics
README, "Views without access calls"). `GraphicsV3dStorageSetUp` in
`memory.c` sets the storage, the job forms and that value together, so they
cannot disagree, and the module logs the forms once at bring-up. The storage
table also keeps the library's Import callback, so the service reports
feature bit 5 and a client can import a display image (`import_buffer`, see
the graphics README, "Imported buffers"). Bind maps imported storage like the
library's own. Its cache policy comes from the process that made it, which
the service cannot check, so only storage that needs no cache work should be
imported. Display images on the Raspberry Pi 4 come from the uncached device
pool. On the Raspberry Pi 5 they take the policy of the scaler's DMA context,
which no board run has checked yet. A session job gets device uses only on the mappings
its lists and tile ranges name, and the GPU reaches its other buffers
without one. Before the GPU starts a job, the library begins one use on each
mapping the job names, without waiting. When a client holds conflicting CPU
access to one of them, the uses begun so far are ended again and the job
tries again on the next call, so it never holds some buffers while it waits
for others. After the GPU has stopped the job, every use ends. Poll answers
`OS_EOK` only after that. When ending a use fails, the use stays active, the
first failure is logged, and Poll tries again on each call. The GPU is free
already, so the next job is not held up.

Only the timer entry point may run the power cycle function of the module, so
no callback of the core ends up in `DeviceReset`, which waits for deviced. After
three failed resets in a row the device is Failed: queued and later jobs end
with `OS_EDEVFAULT`, and the job that ran keeps its buffers, because nothing
proves that the GPU stopped it. Poll reports that with `OS_EDEVFAULT`. For the
same reason no MMU flush runs on a Failed device, so Unbind answers `OS_EBUSY`
for ever and the storage of the buffer stays: the GPU could still reach its
pages through an old TLB entry. Destroying the core stays busy too.

Rules for the module that follow from the library:

- Bring-up runs after `DMAOpen` and `DeviceStart`. The module powers the GPU
  (`DevicePrepare`), checks the version with only the hub mapped, maps core0
  (and sms on 7.1), opens the DMA context, starts the device, and then calls
  `GraphicsV3dBackendCreate`. The DMA context comes before the start, because
  deviced refuses `DeviceStart` for a driver that holds no DMA context. On 7.1 the library clears the sms power off
  state itself, as the first bring-up step, and touches core0 only after
  that.
- Create the V3D extension only once `GraphicsV3dBackendState` reports
  Running: the library reads the identity registers during bring-up, and
  `ReadIdentity` answers `OS_EBUSY` before that. Call the timer entry point
  until the state is Running or Failed.
- A failed bring-up attempt counts as a failed reset. The next attempt is a
  full reset with a power cycle, on a later timer call, and after three
  failures in a row the device is Failed.

## The module

`module/` is the driver `v3d.dll` (stage 3 of the design). deviced loads it
for `brcm,2711-v3d` and `brcm,2712-v3d` (`module/v3d.yaml`). The firmware
trees ship that node disabled, and the `vali-v3d` overlay enables it. The
module is built for the Raspberry Pi images only (`VALI_PLATFORM=rpi`). It
drives one GPU.

| File | Duty |
| --- | --- |
| `module/device.h` | The device record, the start, service and life enums, the limits, and the functions the files share. |
| `module/platform.c` | The variant from the compatible list, the register blocks, the device stages, the DMA context, the backend, the undo, and the power cycle function. |
| `module/interrupt.c` | The fast handler, the setup of each interrupt line, and taking the collected bits. |
| `module/service.c` | The core, the extension and both protocols, and the worker step. |
| `module/session_handle.c` | The session handle calls for the core, and the end of the session of a closed handle. The rest of the handle service is `modules/graphics/session-handle`. |
| `module/main.c` | OnLoad, OnUnload, OnEvent, the driver contract, the interrupt event, the worker job and the locks. |

`platform.c`, `interrupt.c`, `service.c` and `session_handle.c` hold every
decision and call only DDK functions, the graphics libraries and the
session-handle library. The host harness builds them
unchanged (`graphics-v3d-module-*` in `testing/graphics`). `main.c` holds what
needs the module runtime.

### Start

When deviced hands over the device, the module picks the variant from the
compatible list, in firmware order. It creates the interrupt event and runs
the start steps (`V3dPlatformStart`):

1. DevicePrepare. deviced powers the GPU and starts its clock through the
   owner of the pm node.
2. Read the register ranges and map the hub block, and only that block.
3. Check the version in `HUB_IDENT1` (`GraphicsV3dBackendCheckVersion`).
4. Map core0, and sms on V3D 7.1.
5. Install the fast handler on every interrupt line (one on 4.2, two on 7.1).
6. Open the DMA context with the address limit the MMU reports.
7. DeviceStart. deviced answers `OS_ECANCELLED` when the driver holds no DMA
   context, so the context is opened first (see
   [the DDK's DMA notes](../../../docs/ddk-dma.md)).
8. Create the backend. Bring-up starts there, with the sms power up on 7.1.

Each step logs its failure with its name. A failure undoes the steps before it
in reverse order. An undo step that fails stops the undo and keeps that step,
and unload tries again from there.

When the hub reads zero, as it does on a machine without a V3D, step 3 logs
that no GPU answers, the hub is released, DeviceStop runs and the module
stops. core0 is never mapped or read. The same happens for a GPU of another
version than the compatible names. On QEMU's `raspi4b` machine the module
does not get that far. The bus bridge of the GPU reads zero there too, so
the pm block of the `brcm-soc` driver refuses the reset and DevicePrepare
fails with `OS_EDEVFAULT` (24). Step 1 logs that and the module stops with
nothing held. A boot on 2026-12-05 showed exactly this (BUILDING.md, "V3D
module").

The worker then calls the timer step until the library reports Running or
Failed. On Running it creates the core and the extension and attaches both
protocols (`V3dServiceStart`). The core gets the device's ID, the monotonic
time of its creation as its generation, and the limits of section 6.9 of the
design. On Failed, or when the service cannot be attached, the device is
released. deviced asks which protocols the device serves right after the
registration, while the GPU is still coming up, and gets no answer then. So
once the service is attached the worker sends the `device_protocol` event of
the driver contract with "graphics" to its subscribers, which is deviced. A
later query is answered the same way.

### Interrupts and the worker

The fast handler reads `V3D_INT_STATUS` of core0 and of the hub, writes the
same value back to `V3D_INT_CLEAR`, adds it to that block's word in the memory
it shares with the module, and signals the event. Failed writes and signals
are counted there, and the module logs the count. Both lines of 7.1 run the
same handler on both blocks.

OnEvent takes the event and wakes the worker job. It does not enter the
library. The job that reads the module's I/O set and calls OnEvent also
receives the replies from deviced. A power cycle waits for such a reply while
the worker holds the module lock, so OnEvent waiting for that lock would never
end.

The worker job waits until the next timer step is due (every 10 ms) or until
it is woken. Each pass (`V3dDeviceStep`) hands the collected bits to the
library, calls `GraphicsProtocolProgress`, and when the timer step is due,
hands in the bits that came meanwhile and calls `GraphicsV3dBackendTimer`.

### Session handles

A session ends when its client is gone, also without `close` (see "Session
handles" in `modules/graphics/README.md`). The worker starts the handle
service (`V3dSessionHandlesStart`) once the library reports Running, right
before the graphics service, because the first `open` needs it. A handle
service that cannot start stops the device, as every `open` would fail.

The cleanup job waits for closed handles without a lock. For the IDs it reads
it takes `g_lock` and calls `GraphicsProtocolSessionHandleClosed`. A session
whose jobs still run stays closing (one notice line), and a later worker step
frees it.

Unload ends the worker first. Then it tells the handle service to stop, joins
the cleanup job without `g_lock`, which the job needs, and closes the handle
service. Only then does the graphics service stop. From the stop on, `open`
answers `OS_EBUSY`.

### Reset

The power cycle function is one `DeviceReset`. deviced releases the reset of
the V3D node, which the pm block of the `brcm-soc` driver turns into holding
the GPU in reset, and then takes it again with the clock running. Nothing
else of the device changes: the clock, the register mappings, the interrupt
lines, the DMA context and the stage stay. deviced does not ask whether DMA
or interrupt lines are in use for a reset, so the backend keeps both. A
reset does not end in DeviceStart, because the stage never changed.

A reset that fails part way may leave the GPU held in reset. deviced then
accepts only another `DeviceReset` or `DeviceStop` for the device. The
library counts the attempt as failed, and its next attempt calls
`DeviceReset` again, which releases what is still held and takes back what
was released. After three failed attempts the library is Failed and calls
nothing more. Unload still releases the device from there:
`V3dPlatformStop` closes the DMA context and destroys the interrupt lines,
which deviced handles without looking at the reset, and then `DeviceStop`
passes deviced's idle check and skips the reset entry it could not take
again. The service in front of it is only destroyed when no job or mapping
is left, because a Failed library keeps those (see above).

### Serialization

The core, the extension and the library expect one caller at a time. The
module gets that from a rule, and the host test `graphics-v3d-module-reset`
in `testing/graphics` checks it.

The module runtime runs each Gracht request as its own usched job, calls
OnEvent from the job that reads the module's I/O set, and runs the worker and
the cleanup job of the session handles as two more jobs. The module keeps the one execution unit a process starts with,
so no two jobs run at the same time. A job runs until it waits on a usched
lock or condition, sleeps, or waits for a reply from another process.

A graphics request never waits inside the core, the extension or the library.
The SHM and DMA calls they make and the syslog write are system calls that
return at once, and they call no other service.

Sending a reply or an event never waits and does not switch jobs. On the Vali
link `gracht_server_respond` goes through `vali_link_send_client` to
`gracht_vali_send`. When the IPC buffer of the client is full, the runtime
copies the message into a queue for that client, and the send returns. A job of
the runtime sends the message when there is room. The graphics code does not
depend on this. No state may be kept across a send:

- A request handler sends its reply after its last use of the core. What it
  needs for the reply is in its own local variables.
- The late reply of a wait is sent from a copy of the request, after the wait
  entry and the place of the request are free (`__AnswerKept` in
  `modules/graphics/common/wait_replies.c`). If another job ran during the send,
  a new wait could use both.
- Detach refuses new requests before it sends its replies
  (`GraphicsProtocolDetach`).

`graphics-protocol-waits` in `testing/graphics` runs another job's work in the
middle of these sends.

A client that never empties its buffer holds nobody up. The worker sends late
replies with the module lock held, and it goes on at once. The runtime keeps at
most 48 KiB of replies and 32 KiB of events for one client. A reply beyond that
is not kept. The send returns an error, and the client gets an error event for
its request instead.

The worker waits inside the library in one place: the power cycle, while
deviced answers. Request jobs run then. The library allows it. While it
resets, every entry other than the timer step leaves the GPU alone: Start
queues the job, Bind and Unbind write only the page table, and only the timer
step runs the power cycle. The worker calls `GraphicsV3dBackendTimer`
directly, so the core is never inside a call while the worker waits. The test
sends requests over the host transport at that moment (a new buffer and its
mapping, a released mapping, a list job, polls and a wait). It checks that no
register is touched, that the power cycle is not entered again, and that
everything the requests did takes effect after the reset.

The module lock covers the module's own entries: registration, the worker
step, the end of a session by its handle, the protocol query and unload. OnEvent takes only the event lock, see
"Interrupts and the worker".

Raising the number of execution units breaks this rule. Request jobs would
then run at the same time as the worker and as each other.

## Not in version 1

| Feature | What it needs |
| --- | --- |
| Texture formatting jobs (SUBMIT_TFU) | A typed TFU operation with its register values and buffer ranges, rules like those above, and a TFU queue in the backend. |
| Compute jobs (SUBMIT_CSD) | A typed CSD operation with its configuration words, the shader and uniform ranges, and a CSD queue in the backend. |
| CPU jobs (SUBMIT_CPU) | Indirect compute, timestamp and performance queries run by the service on the CPU, each as a typed job. |
| The cache flush flag | A flag of the command list, a cache clean step after rendering in the backend, and its feature bit. |
| Performance counters | Counter objects in the service, their attachment to jobs, and a way to read them. |
| Reset counters | A count of GPU resets, for the whole device and for each context, kept by the recovery path. |
