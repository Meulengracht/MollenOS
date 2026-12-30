# Native graphics service

The common library implements authenticated sessions, contexts, managed
buffers, GPU mappings at fixed addresses, client views of buffers, explicit CPU
intervals, bounded multi-buffer submission, stable completions, waits with a
deadline and deferred cleanup. The test
backend exercises upload, delayed fill and copy jobs and readback through Gracht
with both host allocation and native SHM storage. It uses the same core as the
Vali build.

Pi 4/5 V3D remains the first hardware target, with Qualcomm Adreno next. The V3D
extension is a library of its own, `graphics-v3d` (see [its notes](v3d/README.md)).
It answers V3D identity queries and turns command list submissions into jobs of
the common core. Mesa will use native generated bindings; this increment adds no
libdrm compatibility layer.
The contract direction follows [the Mesa requirements](../../docs/graphics-mesa-requirements.md)
and [the roadmap](../../docs/graphics-roadmap.md).

## Code boundaries

| Component | Responsibility |
| --- | --- |
| `common/service.c`, `session.c`, `context.c` | Device/session/context identity, authentication and lifecycle. |
| `common/resources.c` | Bounded table, reservation and fence storage allocation. |
| `common/buffer.c`, `cpu_access.c`, `transfer.c` | Zeroed storage, creation retries, explicit CPU intervals and copy helpers. |
| `common/mapping.c` | GPU mappings: creation retries, lookup, release and unbind during cleanup. |
| `common/client_view.c` | Client views: export, retries and revoke during cleanup. |
| `shm/storage.c` | Native committed SHM that a token can share, persistent mappings, reusable kernel CPU sessions, client view tokens. |
| `common/admission.c` | Request checks, replay, reference resolution, Prepare, publication and rollback. |
| `common/progress.c` | Context ordering, dependency polling and release, backend start/poll and final publication. |
| `common/completion.c`, `collection.c` | Stable completion references and deferred resource release. |
| `common/wait.c` | Wait table: registration, deadlines, early ends and handing over answers. |
| `common/progress_record.c` | Progress records of importing sessions and `open_progress`. |
| `session-handle/service.c` | The kernel handle service behind the session handles, used by the V3D and the bcm-display module: cleanup queue, registration, cleanup job, and making a handle and revoking its token. |
| `edid/` | Reads the EDID of a monitor into a list of modes, for the display drivers. No hardware code. See [its README](edid/README.md). |
| `common/protocol.c`, `requests*.c` | Gracht authentication, conversions and common replies. |
| `common/wait_replies.c` | Wait requests kept for a late reply, and sending those replies. |
| `common/include/graphics/execution.h` | Storage, job and GPU memory callbacks; proposed recovery interface. |
| `common/requests_v3d.c`, `common/include/graphics/protocol_v3d.h` | V3D requests: authentication, and either the attached V3D handlers or `OS_ENOTSUPPORTED`. |
| `v3d/` | The V3D extension library: identity, command list rules, retry key and the hardware interface. |
| `v3d/hardware/` | The V3D hardware backend of the Raspberry Pi 4 and 5 (`graphics-v3d-hardware`): page table, job queue, DMA uses, reset. |
| `testing/graphics` | Linux host storage, typed fill and copy protocol, fault injection and acceptance clients. |

`graphics-core` has no Gracht dependency. It uses the existing libos fence pools
and buffer reservations. `graphics-common` adds generated bindings and request
handlers. No alternative fence or buffer-dependency algorithm is introduced.
The test protocol is built and registered only by the host harness.

## Module integration

1. Create a core with `GraphicsServiceCreate`. DeviceGeneration must change for
   every service incarnation/device replacement in a boot, including replacement
   inside the same process. The module supplies that boot-stable identity.
2. Keep backend callback tables and device state valid until core destruction
   succeeds. Supply complete storage/job tables and nonzero resource limits to
   enable managed buffers. `MaxJobDependencies` is the only limit that may be
   zero then. Zero resource limits and absent storage/job callbacks
   preserve the original context-only configuration. Memory callbacks are
   optional and need storage callbacks. Supply them to enable GPU mappings.
   Client view callbacks are optional too. They sit in the storage table, because
   only storage that the kernel can share can supply them.
   Session handle calls are required (`struct GraphicsSessionHandleOps`): the
   core asks for one handle for each session (see "Session handles"). A
   service without them is not created.
3. Bind one receiving link through `GraphicsProtocolAttach`. Use
   `GraphicsAuthenticateVali` on Vali: request fields never supply the principal.
   Attach also allocates the storage for kept wait requests.
4. Run requests, disconnects, progress and collection on one serialized executor.
   Callbacks must not reenter the core or wait for another request on that executor.
   The send of a reply does not wait for the client on Vali, and no other request
   runs meanwhile. The protocol layer does not depend on that and keeps no state
   across a send.
5. Call `GraphicsProtocolProgress(server, now)` on backend events and on a
   timer, independently of clients. `now` is the current monotonic time in
   nanoseconds (see "Waits"). One call advances the core and sends the replies
   of the waits that ended. The timer interval is how late a timeout reply can
   be. Completion polls and waits do not advance work. Call
   `GraphicsServiceCollect` to retry cleanup after a resource release failure.
   Without an attached protocol, call `GraphicsServiceProgress(service, now)`.
6. Give the resource ID of each closed session handle, which the kernel
   reports, to `GraphicsProtocolSessionHandleClosed`. This is how a module on
   Vali learns that a client is gone, as gracht gives a server no notice of it
   on the Vali link. A transport that has such a notice forwards it through
   `GraphicsProtocolDisconnected`. Both end the client's sessions the same way
   and free its kept wait requests without a reply.
7. Stop request dispatch, detach protocols and destroy the core at shutdown.
   Detach answers every pending wait with `OS_ECANCELLED`, so detach before
   destroy. `OS_EBUSY` from destroy means accepted work remains. Backend errors
   preserve resources. Continue progress with `GraphicsServiceProgress` and
   retry destroy. Do not free the backend on failure.

The generated callbacks permit one attached graphics service per module process.
The core itself has no globals. The host uses Linux connection credentials through
a separate adapter; these are never interpreted as Vali kernel credentials.

## Session handles

Every session is tied to a kernel handle that its client holds, so a session
ends when its client is gone (stage 4 of
[the session end design](../../docs/display-session-end-design.md)). The
display module does the same for its sessions.

1. `GraphicsSessionOpen` asks the module for a handle last (`Create`), after
   every check and after a free slot was found. The module makes a resource
   with the kernel's handle service calls and a single-use grant token for the
   caller's security group, and closes its own reference. A failed `Create` is
   logged and is the answer of `open`, and no session exists.
2. The slot keeps the resource ID and the token. The reply of `open` carries
   the token (contract version 2). A repeated `open` returns the same token. A
   token that cannot be encoded closes the session again.
3. The client imports the token (`OSHandleImport`) and keeps the handle until
   after `close`.
4. When the client closes the handle, or its process ends, the kernel reports
   the resource ID to the module, which calls
   `GraphicsProtocolSessionHandleClosed`. The session is marked closing, its
   waits end without a reply, and it is collected, as on a disconnect. While
   accepted jobs run the answer is `OS_EBUSY`, and progress frees the session
   when they have ended. An ID that no session has answers `OS_ENOENT`, which
   is normal for a client that closed its session before its handle.
5. The token is revoked once, when the session has closed, whatever closed it.
   A failed revoke is logged and not tried again.

`session-handle/service.c` is the module's half: the cleanup queue, the
registration, the cleanup job and the order of start, stop and close, which
the top of that file explains. Both modules link it and add only their lock
and the call that ends a session (`struct SessionHandleConfig`).

A principal that a token cannot name (zero, or above `UINT32_MAX`) gets no
session.

## Buffer and job lifecycle

### Buffers and request IDs

Buffer creation returns a typed, session-local reference to zeroed storage. The
storage size and the buffer count stay charged to the session until the storage
is destroyed, also after the public reference has been released. Byte ranges
are checked by subtraction, so they cannot wrap around. No CPU pointer or
physical address crosses IPC. A GPU address crosses IPC only as the result of a
mapping call (see below).

Contexts, buffers, mappings and jobs each have their own sequence of creation
or request IDs in a session. Each ID is nonzero and larger than the last one
that was accepted. The retry rules are the same for all of them:

- An identical retry of a live request returns the same reference.
- A changed retry returns `OS_EPROTOCOL`.
- A released ID, or one at or below the last accepted ID, returns `OS_ENOENT`.
  It cannot create work again.
- A failed request uses no ID.

A context creation retry returns `OS_EBUSY` while that context is closing. If a
client is unsure whether a request was accepted, it repeats that request before
it uses a higher ID. The saved results are bounded by the object and job tables.

### What a job names

A job is described by `struct GraphicsJobRequest` in `job.h`:

- One context. Jobs of the same context run in request order, also when table
  entries are reused.
- A list of accesses, at least 1 and at most `MaxJobAccesses`. Each access names
  a buffer or a mapping, and a mode: read, write or overwrite. A mapping access
  also uses the mapped buffer. Overwrite means the job replaces the whole
  contents, so a failed earlier writer does not make it fail.
- A list of dependencies, at most `MaxJobDependencies`. Each one is a completion
  of an earlier accepted job in the same session. The new job's own entry is
  not visible yet, so forward and self dependencies cannot be formed.
- A key of `GRAPHICS_JOB_KEY_BYTES` (168) bytes. The typed extension builds it
  from every field of its command that the core does not compare itself, in a
  fixed byte order, with the unused bytes zero and without C padding. The core
  compares the real bytes, never a hash, so two different commands cannot
  match. The size fits the largest command, the V3D command list.
  The key is not a command ABI and must not hide buffer references.

The module sets both list limits in `GraphicsResourceLimits`. The wire reports
them through `get_job_limits`. They are capped by `GRAPHICS_MAX_JOB_ACCESSES`
(64) and `GRAPHICS_MAX_JOB_DEPENDENCIES` (16).

### Session jobs

A job has one of two forms, set in the request's `Form`:

- A list job uses the buffers and mappings its accesses name, with their
  modes. Everything above describes it.
- A session job names no buffers. It counts as a writer of every buffer that
  has a live GPU mapping in the session when the job is accepted. A live
  mapping is one whose reference still resolves. A mapping created later, or
  one already released, is not used by the job.

A session job lets a client send a job that uses thousands of buffers without
a list. Accepting, starting and finishing it takes the same time however many
buffers and mappings the session has. Its accesses are the mappings that the
typed command points the hardware at, each with mode Write. The core resolves
them for Prepare only, and counts them against `MaxJobAccesses`. They add
nothing to what the job uses, which is already every live mapping.

The rules of a session job:

- Order. It starts after every earlier job of the session has ended, in any
  context. Every later job of the session, list or session, starts after it
  has ended. Jobs of other sessions are not affected.
- Failure. A failed session job marks no buffer contents invalid, and a failed
  earlier writer of a buffer does not make a session job fail. Only an explicit
  dependency on its completion passes a failure on.
- Lifetime. It keeps every mapping it uses bound, and the storage of those
  buffers alive, until it has ended. Releasing such a buffer or mapping removes
  the client's reference at once.
- Waits. `wait_buffer` and PendingUses count each pending session job that was
  accepted while the buffer had a live mapping.
- Service CPU access. `GraphicsBufferBeginCpu` on a buffer that a pending
  session job uses returns `OS_EBUSY`. A session job is refused with `OS_EBUSY`
  while any buffer of the session has a CPU interval of the service, mapped or
  not.
- Retries. The form is compared like every other field. A retry in the other
  form returns `OS_EPROTOCOL`.
- Hardware. The backend gets only the mappings the command names, and nothing
  does cache work for the other buffers the job uses. A hardware backend may
  offer session jobs only when no buffer needs such work: the device sees the
  CPU cache, or every CPU mapping of its buffers is uncached (see
  `GraphicsJobOps` in `execution.h`). The V3D hardware library offers them
  on its uncached device storage (`v3d/README.md`).

How the core keeps these rules without a walk over the buffers:

- Each session numbers its accepted session jobs (`SessionJobsAccepted`) and
  records the number of the newest one that has ended (`SessionJobsEnded`).
  The order rule makes session jobs end in the order they were accepted, so a
  session job is pending exactly when its number is larger than
  `SessionJobsEnded`.
- Each mapping records the session's number when it was bound and when it was
  released. The session jobs with a number between the two use it.
  `GraphicsMappingSessionUses` counts the pending ones from these numbers, and
  Unbind, `wait_buffer`, PendingUses and CPU Begin read that count.
- A buffer points to its one bound mapping (`GraphicsBufferSlot.Mapping`).
- Each session counts the buffers whose CPU interval is not Idle
  (`CpuIntervals`). Every change of a CPU interval's state goes through
  `GraphicsSetCpuState`, which keeps the count.
- Each session has one more libos reservation, the session reservation. Only
  session jobs publish on it, always as Overwrite. It gives a session job the
  same publish, poll and finish path as a list job. List jobs never publish on
  it, so a failed session job cannot fail them through it, and an Overwrite
  does not need earlier contents, so it cannot fail a later session job
  either. The order comes from progress, not from this reservation.

The core checks references, not byte ranges. Ranges belong to the typed
command. Prepare gets one `GraphicsResolvedAccess` for each access, in the
client's order and without merging. Each entry holds the backend storage
object, the buffer size, the mode, and for a mapping access the GPU address and
the backend mapping state. Prepare checks its ranges, for example with
`GraphicsBufferRangeValid`, and rejects a command that does not fit.

### Admission

`GraphicsJobSubmit` runs these steps in order:

1. Authenticate the session and check the shape of the request: the ID, the
   form, the list lengths and the modes. A session job's entries must be
   mappings with mode Write.
2. Look for an earlier job with the same request ID. An identical retry returns
   its completion without calling Prepare again. A retry that differs in the
   context, any access, any mode, any dependency, their order or the key
   returns `OS_EPROTOCOL`.
3. Choose a free job entry. It stays free until the last step.
4. Resolve the context and every access. A buffer with CPU access active or
   ending makes the job fail with `OS_EBUSY`, for every access that reaches it.
   A session job fails with `OS_EBUSY` while any buffer of the session has CPU
   access.
5. Resolve the dependencies. A dependency that has already ended is recorded by
   its result. A pending one gets a fence reference.
6. Take the job's completion fence.
7. Call Prepare.
8. Publish all accesses through libos in one step. A session job publishes on
   the session reservation instead.
9. Record the job and count it on its context, buffers and mappings. A session
   job gets its number and counts only on its context.

Publication is the acceptance boundary. Nothing after it can fail or allocate.
A failure in steps 4 to 8 gives back exactly what the earlier steps took: the
prepared backend job, the completion fence and the dependency references. No
request ID, counter or table entry changes. A lost reply can be recovered
without preparing or running the job twice.

libos merges accesses that reach the same storage. A buffer named twice, or once
directly and once through its mapping, is tracked as one access. Equal modes
stay as they are. Different modes become write, because a mix of read and
overwrite still needs the earlier contents. A job counts once on each buffer and
mapping it uses, however many accesses reach it.

### Progress

A waiting job starts when all of these have ended:

- the earlier jobs of its context, and every earlier job of the session when
  either job is a session job,
- the earlier users of its buffers: a reader waits for the last writer, and a
  writer waits for the last writer and every reader,
- its explicit dependencies.

The core checks this at two moments. The first is the submit: a job that
nothing blocks is handed to the backend's Start before the submit is answered,
so it does not wait for the next progress call. The second is every
`GraphicsServiceProgress` call, which starts the jobs that had to wait. A job
ends only in a progress call, also when it could not start: a failed
dependency or a rejected Start at the submit is recorded on the job, and the
next progress call publishes it.

Two readers of the same buffer do not wait for each other, unless they share a
context. A failed earlier writer whose contents a job needs, or a failed
explicit dependency, fails the job without calling Start. A Start failure must
guarantee that no execution began. A Poll error gives no proof that the job
stopped, so the job stays running and keeps everything it uses.

Each `GraphicsServiceProgress` call advances every job, then releases every
reference that waiting jobs hold to fences that ended, then collects, and then
checks waits. The fence pool size in `resources.c` depends on the order of the
first three. Waits come last, so a wait sees every job that ended in the same
call. Waits hold no fence references.

When a job has stopped, libos publishes its result before the core drops the
job's counts. Only then can a released buffer be destroyed or a released
mapping be unbound.

### Completions and release

A completion always names one submission. Later submissions cannot change its
meaning. `poll_completion` returns `OS_EINPROGRESS` while the job is pending.
`OS_EOK` means its separate result is available, including a failed job result.
`wait_completion` asks the same question with a deadline and answers once the
job has ended (see "Waits"). Polling, a timed out wait or releasing a handle
never cancels accepted work.

Releasing a buffer, a mapping or a completion removes the public reference at
once. Releasing a buffer also revokes its view token (see "Client views"). An
accepted job keeps every buffer and mapping it names until it has ended, and a
session job every mapping it uses. A released mapping is unbound after its
last job ended. Context release
instead leaves a visible closing context and returns `OS_EBUSY` until accepted
work ends, so retry it after progress. Session close drops all public
references, prevents new work and drains accepted jobs. Cleanup can finish after
a client disappears.

A permanent backend failure can keep shutdown busy without end. Native reset,
quarantine and process-death recovery are not implemented here. Recovery must
not fake a completion just to free a buffer.

## GPU mappings

A mapping binds one whole buffer into the device's GPU address space. Mesa's V3D
driver writes GPU addresses into its command streams before it submits them, so
an address must not change while the buffer is mapped.

Create a mapping with `GraphicsMappingCreate` (wire: `create_mapping`). The
client names a buffer it holds and gets back a typed mapping reference, the GPU
address and the length. The backend picks the address. The client never does.
The length is the size of the buffer. `GraphicsMappingQuery` (`query_mapping`)
returns the address, the length and the buffer reference used at creation.

Mapping creation IDs form their own sequence, separate from contexts, buffers
and submissions. The retry rules are the same as for buffers:

- An identical retry of a live create returns the same reference and the same
  address. The backend is not called a second time.
- A retry with the same ID and another buffer returns `OS_EPROTOCOL`.
- An ID that was released, or one at or below the last used ID, returns
  `OS_ENOENT`.
- A failed create uses no ID and leaves nothing bound.

The retry check compares with the stored buffer reference. It therefore still
succeeds after the buffer's own reference was released.

A buffer can have one bound mapping at a time. A second create for the same
buffer returns `OS_EBUSY`. This also holds while a released mapping waits for
its unbind. `MaxBuffers` bounds the mappings in a session, and
`GraphicsResourceLimits` keeps its layout. The mapping table is allocated at
setup, with `MaxBuffers` entries per session.

`GraphicsMappingRelease` (`release_mapping`) removes the public reference at
once and then tries to unbind. If the backend Unbind fails, the mapping stays
bound and its address stays reserved. `GraphicsServiceCollect` retries the
unbind later, the same way it retries buffer destruction. Session close, client
disconnect and service destroy release mappings through this same path.

A mapping keeps its buffer's storage alive. Releasing the buffer's reference
while it is mapped keeps the storage, and its bytes stay charged to the session.
The storage is destroyed only after the last Unbind has succeeded. Collection
unbinds mappings before it destroys buffers, so both can finish in one pass.

A job may name a mapping instead of its buffer. The mapping then counts the job
in `PendingJobs`, and Unbind waits until that count is zero. Unbind also waits
until no pending session job uses the mapping (see "Session jobs").

### Backend memory callbacks

`struct GraphicsMemoryOps` in `execution.h` has two callbacks. Set the backend's
`Memory` field to enable them, and leave it NULL for a backend without mappings.

- `Bind(device, storage, length, addressOut, mappingOut)` gets the backend's own
  storage object from `GraphicsStorageOps.Create` and the number of bytes to map.
  It returns a nonzero GPU address and a pointer to the backend's state for this
  mapping. A hardware backend finds the pages the device can reach from its
  own storage object, for example through the DMA mapping it keeps there.
- `Unbind(device, storage, mapping)` gets the same storage and state back. On
  failure the core keeps everything and calls it again later.

The backend must never give an address that is still bound to another mapping.
Without memory callbacks, mapping calls return `OS_ENOTSUPPORTED` and feature
bit 1 is not reported. Everything else works as before.

## Existing synchronization facilities

Each private buffer uses an `OSBufferReservation`. A job publishes all its
accesses in one `OSBufferAccessTryPublish` call. libos records the earlier
users each access must wait for. A partial write passes on the error of a
failed earlier writer. A full overwrite can replace invalid contents once the
earlier accesses ended. Each reservation has `MaxJobs` reader entries, so a new
read never fails because the reader entries are full.

CPU copies use the same reservation rules and are rejected while any accepted
job uses the buffer. With SHM storage, BeginCpu returns a local view only after
kernel access succeeds. EndCpu success confirms that access stopped. Failure
keeps the interval protected, and collection retries only End, without
repeating a read or write. Publication is finished after a successful kernel
End, so jobs cannot race unresolved CPU access.

Fence storage stays private to the service. Clients get authorized graphics
references and cannot bind the pool or signal a completion. The pool holds
`MaxJobs + MaxBuffers` fences for each session: one for every job entry in use
and one for every buffer's CPU interval. No other fence can stay alive, because
a job holds references only to fences that have not ended, and progress
releases those references once the fences end. The session reservation holds
only the completion of the newest session job, and collection reclaims it in
the same pass that frees job entries. The comment above
`__PoolCapacity` in `resources.c` gives the full reasoning. A shortage would
only make admission or CPU begin return `OS_EBUSY`, since nothing after
acceptance takes a fence.

All common tables, synchronization records, dependency scratch, the wait table
and the storage for kept wait requests are allocated at setup. Backend buffer and preparation allocations happen before
acceptance. Every scan is bounded by session and object limits, and cleanup and
progress allocate no common storage. Limits currently cap buffers at 256 MiB
each, 4096 buffers and 64 jobs per session, 64 accesses and 16 dependencies per
job. The mapping table uses the buffer limit. A session job needs no tables of
its own: one more libos reservation for each session, and a few counters and
numbers in the session, buffer, mapping and job entries.

The libos dependency scratch of each job has room for `MaxJobAccesses *
(MaxJobs - 1)` entries, because each unique buffer can wait for every other job
of the session. A session job stores at most one entry there, for the
previous session job, and only while that job has not ended. Each buffer also
has its own libos reservation with `MaxJobs` reader entries. This grows quickly: at all maximum limits the tables take about
9.1 MiB for each session and about 585 MiB for 64 sessions, all of it allocated
when the service starts. Modules should choose limits that fit their device.
The harness test `graphics-table-sizes` prints the numbers for a range of
limits. The harness configures much smaller limits for the other tests.

## Protocol scope and next integration

Common version 1 keeps its existing messages and device-description layout. New
operations are additive. Feature bit 0 reports managed buffers and stable
completion references. Feature bit 1 reports GPU mappings (operations 14 to 16).
Feature bit 2 reports client views (operation 18, `export_buffer_view`).
Feature bit 3 comes only with bit 2. It says that a client may use its views
without CPU access calls (see "Views without access calls"). Feature bit 4
reports progress records (operation 22, `open_progress`, see "Progress
records"). It comes only with bits 2 and 5. Feature bit 5 reports imported
buffers (operation 23, `import_buffer`, see "Imported buffers").
`get_resource_limits` reports the buffer and job table limits, and
`get_job_limits` (operation 17) reports the limits on the lists of one job.
`wait_completion` (operation 19), `wait_buffer` (operation 20) and `wait_jobs`
(operation 21) come with feature bit 0. They need no backend callbacks. The
common contract has no submit operation. Each typed extension has its own,
which follows the job rules above.

Every service registers the V3D protocol. A service without the V3D extension
reports extension version 0, and answers each V3D request with
`OS_ENOTSUPPORTED` after it has authenticated the caller and checked the
session. A V3D module attaches the extension with `GraphicsV3dProtocolAttach`
after `GraphicsProtocolAttach`. Its core must be of the V3D backend kind. From
then on `get_device` reports extension version 1, and graphics-common passes
V3D requests to the handlers of the extension (`graphics/protocol_v3d.h`).
graphics-common does not depend on the V3D library.

The test extension has two jobs. A fill sets a byte range of one buffer. A copy
reads a source buffer and writes a destination buffer, and may name more
buffers or mappings only for ordering. Both run after deterministic device
ticks and reach the bytes only through the storage callbacks. The read and write
messages copy at most 256 bytes for acceptance diagnostics. These messages are
not the production Mesa pixel transport. Mesa reaches the bytes through client
views. The fixture's GPU addresses come from a small software allocator. It has
no DMA mapping, page tables or hardware rendering capability.

The native SHM implementation performs CPU-access transitions. Before adding a
DMA backend, define and verify DDK device-use and cache transitions around
Start and Poll, canonical imported storage identity, and reset and quarantine
behavior. The recovery callback declaration remains
provisional and unregistered. The test backend does not pretend to verify these
hardware boundaries.

See [the host acceptance harness](../../testing/graphics/README.md) for validation.
The library also compiles under Vali's AArch64/Raspberry Pi configuration. This is
a library build, not an installed driver or a native boot/hardware test.

## Waits

A client must be able to wait until a job has ended: for a fence wait, and
before it reads back or reuses a buffer. A polling loop in the client is not
acceptable, and the service executor must never block. So a wait is a table
entry, and no thread sleeps on it. The service keeps the request and sends the
reply later. One wait costs one round trip.

### Time and deadlines

Every time value is an absolute time on the monotonic clock, in nanoseconds.
That clock counts from boot and is the same in every process. On Vali it is
`OSGetTime` with `OSTimeSource_MONOTONIC`, as seconds times 1000000000 plus
nanoseconds. The core never reads a clock. The module passes the time to each
progress call, and tests drive it the same way.

- `GRAPHICS_WAIT_NO_DEADLINE`, the largest 64-bit value, means no deadline.
- A deadline at or before the time of the last progress call has passed. Zero
  has always passed, so a wait with deadline zero is answered at once, like a
  poll. A client library maps a relative timeout of zero to zero. Mesa's buffer
  cache asks that question often, and it must not wait for a progress call.
- Any other deadline is checked on each progress call. A timeout reply is
  therefore late by up to the module's progress interval, and never early.

A time that is older than one passed in before is ignored, so a deadline that
has passed stays passed.

### What a wait answers

`wait_completion` answers in this order:

1. `OS_ECANCELLED` when the service is stopping. This comes before the caller
   and the reference are looked at, because a stopping service answers no
   waits at all. Its sessions are closing, so a lookup would only give a less
   useful answer, and a registered wait would stay pending until the next
   destroy attempt.
2. `OS_ENOENT` when the completion reference does not resolve.
3. `OS_EOK` when the job has ended. Result holds the job result, which can be a
   failure, because a failed job has also ended.
4. `OS_ETIMEOUT` when the deadline has passed first.

`wait_buffer` asks Mesa's `WAIT_BO` question: "have all accepted jobs that use
this buffer ended?" It counts every job that names the buffer, directly or
through a mapping, in any context, also a job accepted while the wait is
pending. It also counts every session job accepted while the buffer had a live
mapping. That is the count `query_buffer` reports as PendingUses. It has the
same rules, with "no job uses the buffer" in place of "the job has ended".

`wait_jobs` asks about jobs by request ID: "have all jobs of this session that
were accepted with a request ID at or below this one ended?" A failed job has
ended too, and no result is reported. Jobs with a higher request ID do not
count, also while they are pending, and a released completion changes
nothing. A client that keeps, for each buffer, the request ID of the last job
that used it learns from this when that job has ended, without holding its
completion. So the wait keeps no job slot taken. Mesa's device layer answers
`WAIT_BO` this way, because with session jobs `wait_buffer` would also wait
for later jobs that do not use the buffer.

Its request ID must not be zero, and must not be above the request ID of the
newest accepted job of the session. Both give `OS_EINVALPARAMS`. A job
accepted later with a higher ID than the newest one would not be covered by
an answer given before it, so the service refuses the question. A closing
session answers `OS_ENOENT`, as the other waits do there. The rest is as for
`wait_buffer`. Each check scans the session's job table once.

When the answer is known at once, the reply comes at once and nothing is kept.
Otherwise the wait is registered, and each progress call checks it again with
the same rules. A wait is a question. It has no request ID, and it changes
nothing in the job, its buffers, its mappings or its completion. A timeout
leaves all of them as they were, and the client can wait again or poll. A
client that loses a reply waits again. Several waits may be pending on the same
target, each with its own deadline and its own reply.

### Bound

Each session has a wait table with `MaxJobs` entries, allocated at setup. A
wait is only worth keeping while a job is pending, and a session has at most
`MaxJobs` pending jobs. A client that waits for each of its jobs from its own
thread therefore fits. Completion, buffer and job waits share the table. A
wait on jobs is registered only while one of its jobs is pending, and it names
no job entry and holds no fence, so it does not change this bound or the size
of the fence pool. A full
table answers `OS_EBUSY` at once and keeps nothing. The table is per session,
so one client cannot use up the waits of another. The wire limits keep their
layout. `get_resource_limits` already reports `MaxJobs`.

### Early ends

A wait never keeps a completion, a buffer, a session or the service alive. It
holds no fence and no count, only a pointer to its target's table entry and the
generation it saw. These events end it early:

| Event | Answer | Why |
| --- | --- | --- |
| The completion's or the buffer's public reference is released. | `OS_ENOENT` | It is the answer a new wait on that reference gets. A wait on jobs has no reference, so this does not end it. |
| The client closes the session. | `OS_ENOENT` | Close drops every public reference first, so the same rule applies. The waits end at once, also while close returns `OS_EBUSY` for draining jobs. |
| The client disconnects, or its session handle is closed. | No reply | Nothing can reach the client. The wait entry and the kept request are still freed. A wait that had finished but was not answered yet loses its reply too, so a new client with the same endpoint never gets it. |
| The service stops: protocol detach or core destroy. | `OS_ECANCELLED` | The service stops answering waits. The client cannot wait again here. After a destroy attempt that returned `OS_EBUSY`, a new wait gets `OS_ECANCELLED` at once and nothing is registered. |

All of these differ from `OS_EOK` and `OS_ETIMEOUT`, so a client can tell an
early end from a result and from a timeout.

### Core and protocol layer

`graphics-core` has no Gracht dependency, and waits keep it that way. The seam
is a wait index:

1. A wait request comes in. `requests_waits.c` checks that the request fits in
   the place for a kept request, then calls `GraphicsCompletionWait` or
   `GraphicsBufferWait`.
2. When the answer is known, the core returns it and the handler replies at
   once. Otherwise the core returns `OS_EINPROGRESS` and a wait index. The
   handler copies the request with `gracht_server_defer_message` into the
   place with that index (`GraphicsWaitRepliesKeep`). If that place is not
   free, which only happens when the index rule is broken, the handler undoes
   the registration with `GraphicsWaitDrop` and replies with the error, so no
   wait entry is lost.
3. Progress, release of a completion or a buffer, session close, disconnect, a
   closed session handle and detach can end waits. After each of them, `GraphicsWaitRepliesAnswer` goes
   over the kept requests and calls `GraphicsWaitTake` for each index. That
   call hands over the answer of a finished wait and frees the core's entry in
   one step. The protocol layer then copies the request, frees the place and
   sends the reply from the copy. A reply that the core marked as not to be
   sent only frees the place. The send comes last because it can let other
   requests run, and one of them can get the same index.

The core decides when and with what answer. The protocol layer only stores
bytes and sends. Each answer is handed over exactly once, and each place is
freed exactly once, in `__AnswerKept`, on every path including disconnect.

A wait request is at most 56 bytes encoded (`wait_jobs` is 48). A place holds a request of up to 256 bytes
of payload, which also covers the sender address that a datagram socket link
puts in front of the request. A larger request is refused with `OS_EPROTOCOL`
before the core registers anything. The places are allocated at attach, one per
wait index. Nothing allocates when a wait is registered or answered. Gracht's
own send buffer for a reply comes from its pool, as it does for every reply.

## Native SHM storage and explicit CPU access

Link `graphics-shm` and set the backend's Storage table to
`GraphicsShmStorageOperations()`. Create of that table ignores the device
argument and makes plain SHM, so it can be combined with backends that have
no device, such as the test backends. A hardware backend with a DMA context
creates its storage through that context instead (see "Device storage"
below), and keeps every other callback of the table.

### Storage

The adapter creates ordinary SHM with `SHM_COMMIT | SHM_CLEAN` and read/write
access. The pages are committed and zeroed when the storage is created.

### Device storage

A device that does not see the CPU cache needs storage whose CPU mappings are
uncached, or every job would have to clean and invalidate each buffer. Only
the kernel can make such storage, and only for a DMA context
(`DMACreateStorage`, see [the DMA guide](../../docs/ddk-dma.md), "Long-lived
shared storage").

`GraphicsShmDeviceStorageCreate(context, size, storageOut)`
(`shm/device_storage.c`) creates the storage of one buffer that way. A
hardware backend calls it from its own Create callback and uses the other
callbacks of `GraphicsShmStorageOperations()` unchanged. The V3D hardware
library does this (`GraphicsV3dStorageSetUp` in `v3d/hardware/memory.c`).
The storage is the same kind of object as plain SHM storage: zeroed, rounded
up to whole pages, mapped into the service for its whole life and shared only
through a grant token. So CPU access, client views and Destroy work on it
unchanged. The kernel takes the CPU cache policy from the context:

- A device that does not see the CPU cache, like the V3D of the Raspberry Pi
  4 and 5, gets uncached storage. Every CPU mapping of it is uncached: the
  service's own mapping, every client view and any other mapping in any
  process. The kernel cleans and invalidates the pages before their first
  use and again when the storage is freed. A device mapping of the storage
  reports `Cached == false`, so `DMABeginUse` and `DMAEndUse` do no cache
  work for it and only order the accesses.
- A coherent device, for example on x86, gets ordinary cached storage, as
  plain SHM is. Its device uses work as they always did.

CPU reads of uncached storage are slow. The service itself reads buffers
only for the test read and write messages and the test jobs.

The backend maps the storage for its device with `GraphicsShmStorageHandle`
and `DMAMapSHMPersistent`. The core destroys a buffer's storage only after
Unbind of its last mapping has succeeded, so the device mapping always goes
before the storage.

`device_storage.c` is a file of its own, so a program that links
`graphics-shm` and never creates device storage does not need the DMA calls.

The adapter sets no `SHM_PRIVATE` flag and no key. The kernel refuses to export
private storage, so without `SHM_PRIVATE` the service can hand out a grant token
for it. Without a key the storage has no global name. Another process cannot
reach it by its handle ID either, because the kernel looks every handle up in
the grant table of the caller. A token that the service issues is therefore the
only way for a client to reach the storage.

The storage is the buffer size rounded up to whole pages. A CPU mapping always
covers whole pages, and the kernel maps a token only when all of those pages
lie inside the token range. The bytes after the buffer size are zero at first,
and the service never reads them. Jobs and copies check their ranges against
the buffer size.

### The service's own CPU access

SHMCreate gives the service one mapping, which it keeps for the life of the
buffer. The first CPU Begin opens one kernel access session for the whole
buffer, and later Begin calls reuse it. Every Begin uses `SHMWaitNonBlocking`,
so the service executor never waits inside a callback. Reads ask for
`SHMCpuAccessRead`. Writes and overwrites ask for `SHMCpuAccessWrite`.

Ending CPU access does not unmap the storage or close the session. Destroy
closes the idle session before it releases the attachment. A failed close keeps
the session. A failed release keeps the attachment as it is, and only release
may be called on it again.

`GraphicsBufferBeginCpu` and `GraphicsBufferEndCpu` are service-local APIs.
Begin returns a pointer to the requested range, its length and a typed end
token. The pointer never crosses Gracht. Use Read for reads, Write for access
that needs the previous contents, and Overwrite only to replace the whole
buffer. The kernel session always covers the whole buffer, also for a partial
range.

Before the first End attempt, the local task must stop touching the view. End
takes the result of the CPU operation. A failed write keeps the contents marked
invalid until a full overwrite repairs them. Repeating End with the same result
succeeds until the buffer or the CPU interval is reused. Repeating it with
another result fails. If End fails, the interval moves to Ending, and
collection may finish it later. Reusing a buffer resets its CPU token, so an old
token cannot end access to a new buffer.

Releasing the public buffer reference does not make the end token of an active
local view invalid. A disconnect or a shutdown cannot prove that a local task
stopped using its pointer either. An Active interval therefore keeps its
storage until that task ends it. The module must stop its local CPU tasks
before shutdown can finish. The test read and write messages begin and end
their interval inside one request, so a remote disconnect never leaves a local
pointer behind.

The software fill and copy use the storage callbacks too. Each CPU read or
write is enclosed in a kernel Begin and End. If End fails, the job stays pending
and only End is tried again. The bytes are never read or written twice. This is
CPU execution for testing. It simulates no DMA and no caches.

## Client views

Mesa builds command lists, uploads textures and reads pixels back by writing and
reading buffer memory itself. A client therefore needs its own mapping of a
buffer it holds. A client view gives it one.

The service has a second, older kind of view: `struct GraphicsCpuView`, the
pointer the service itself uses during one of its own CPU intervals. In code
the client's mapping is therefore always called a client view. The wire has
only one kind of view, so the operation and its enum keep the short names
`export_buffer_view` and `GraphicsViewAccess`. Both mean the client view.

### Exporting a client view

`GraphicsBufferExportClientView` (wire: `export_buffer_view`, operation 18) takes a
buffer reference and the access the client wants: read only, or read and write.
It returns a grant token for the whole storage of the buffer, and the buffer
size. The token is bound to the caller: its receiver is the caller's
authenticated principal, which on Vali is the caller's security group. No other
process can attach it, also not the service itself. The token is reusable, so
the client can attach it more than once until it is revoked.

The client then works with libos alone:

1. `SHMAttachToken` gives it its own attachment of the storage.
2. `SHMMap` maps the token range. A read-only token cannot be mapped writable.
3. `SHMAccessOpen` opens its own CPU access session on that attachment.
4. Around every read or write it calls `SHMAccessBeginCpu` and
   `SHMAccessEndCpu`. A read-only token allows only read sessions.

Steps 3 and 4 apply when the service does not report feature bit 3. With bit
3 the client stops after step 2 (see "Views without access calls").

The client keeps its mapping for as long as it likes. There is no graphics
message for each CPU access. The core does not track client CPU access at all.
The kernel keeps the client's sessions and the service's sessions on the same
storage apart: readers run together, and a writer runs alone.

### Retries and failures

A buffer has at most one client view. The first call creates it. A later call with the
same access returns the same token and creates nothing, so a lost reply is
recovered without using up another kernel identifier. A later call with
another access returns `OS_EPROTOCOL`, like every other changed retry in this
service. A failed export leaves nothing behind, and nothing allocates after
setup. A stale, released, cross-session or wrong-type reference returns
`OS_ENOENT`. A closing session returns `OS_EBUSY`.

### Revoke

The token is revoked when the buffer's public reference is released. Session
close, disconnect and service destroy release buffers through the same path.
Collection revokes tokens before it destroys any storage. If Revoke fails, the
token keeps working, so the storage stays as well. `GraphicsServiceCollect`
tries the revoke again, the same way it retries a failed storage destroy or a
failed unbind.

After the revoke the token cannot be attached again. An attachment and a
mapping that the client already made stay valid. That is the kernel's rule.
The kernel keeps the pages until the client releases its attachment, so the
service never has to wait for the client to let go.

### Backend client view callbacks

`struct GraphicsClientViewOps` in `execution.h` has two callbacks, Export and Revoke.
The storage table points to it through its `ClientViews` field. The callbacks sit in
the storage table because only the storage backend knows whether its storage
can be shared. A module that combines the SHM
storage with a hardware backend then gets client views without having to pair two
tables itself. Leave `ClientViews` NULL for storage that cannot be shared, such as the
host allocation storage of the test harness. The core then answers
`export_buffer_view` with `OS_ENOTSUPPORTED`, does not report feature bit 2, and
works exactly as before.

### Jobs and client CPU access

These rules need no tracking in the core. They hold for list jobs:

- A job is accepted whether or not the client holds CPU access at that moment.
- The backend reaches the bytes only through the storage callbacks. When the
  kernel refuses a Begin because the client holds conflicting CPU access, the
  job waits and tries the same step again on a later progress call. It does not
  fail and it does not run. A client reader does not stop a job that only reads
  the buffer.
- The test read and write messages return `OS_EBUSY` in the same situation, as
  they do while a job uses the buffer.
- A client that never ends its CPU access stalls the jobs that use that buffer.
  Buffers are private to a session, so it can only stall its own work and its
  own session close. The service does not try to solve this.

A session job is different, because the client coordinates. The job may use
every mapped buffer, and taking kernel access to each of them would cost a
step for every buffer. So a session job runs without a kernel access step for
each buffer. Keeping the client's own CPU access apart from the GPU is the
client's job: it waits for the buffer (`wait_buffer`, Mesa's `WAIT_BO`) before
it maps the buffer for the CPU, and it does not submit a session job while it
still writes a buffer the job reads. No cache work happens for a session job:
the kernel does cache work only when a device use of a buffer begins and ends,
and a session job takes none. Ending the client's CPU access does no cache
work either (`kernel/api/shm.c`). So session jobs are only correct on hardware
whose GPU sees the CPU's caches, or when every CPU mapping of a GPU buffer is
uncached. The V3D hardware library creates its buffers as device storage,
which is uncached on the Raspberry Pi (see "Device storage"), and offers
both job forms on it.

The test backend's fill and copy jobs touch bytes only through the storage
callbacks, and only for the accesses they read or write. In a session job
those are named mappings, so the test backend takes kernel access only for
the named mappings it reads or writes, and none for the other mapped buffers.
The ordering-only test job touches no bytes in either form.

### Views without access calls

The storage table states whether a client needs CPU access calls on its
views: `ClientViewAccessCalls` in `struct GraphicsStorageOps`, an enum next to
`ClientViews`. `GraphicsClientViewAccessCallsNeeded` is zero and keeps the
rules above. `GraphicsClientViewAccessCallsNotNeeded` makes
`GraphicsServiceFeatures` report feature bit 3
(`GRAPHICS_FEATURE_CLIENT_VIEWS_ANY_TIME`), but only together with bit 2.
`GraphicsServiceCreate` refuses any other value.

With bit 3 a client reads and writes through its view at any time. It makes
no CPU access calls, and it does not wait for jobs for the sake of the CPU
cache. A job then never waits for the client. The client keeps its own order
against the jobs, the same as for session jobs: it does not write a buffer
that a pending job reads, and it waits for a job before it reads what the job
wrote.

Storage may state `NotNeeded` only when no buffer needs cache work: the
device sees the CPU cache, or every CPU mapping of the storage is uncached.
The plain SHM table (`GraphicsShmStorageOperations`) states `Needed`, because
its memory is cached for the CPU. The V3D hardware library states
`NotNeeded` in `GraphicsV3dStorageSetUp`, the function that installs its
device storage and its job forms, so the three cannot drift apart. A backend
that states nothing keeps the value zero, and its features stay as they were.

Uncached memory has one more need, and the cache work of the kernel does not
cover it: a store may still wait in the write buffer of the core that made
it. The client therefore makes a store barrier (`dma_wmb` of `os/barrier.h`)
right before it sends a job, and a read barrier (`dma_rmb`) after it learns
that a job ended and before it reads what the job wrote. Mesa's device layer
and the board test program both do this, with and without bit 3.

### Open work for the hardware backend

`GraphicsJobOps.Start` has no way to answer "not yet". The test backend is fine,
because it touches storage only in Poll. The V3D hardware library answers it
with its job queue: Start only queues the job, and the job begins its DMA
uses when it reaches the head of the queue. A client that holds CPU access
makes the job wait there, and Poll answers `OS_EINPROGRESS` meanwhile.

For a session job the hardware backend takes no kernel access step and does
no cache work for each buffer. That is correct only when the device sees the
CPU cache or every CPU mapping of the buffers is uncached, because ending CPU
access does no cache work. The backend still flushes the GPU's own caches
around the job, which costs the same for any number of buffers.

## Imported buffers

`import_buffer` (operation 23) attaches storage that another process made and
shared through a grant token as a buffer of the session. The first user is
the display module: a client asks it for a shared token of a display image
(`share_image` in `display.gr`), imports that token here, maps the buffer for
the GPU and renders into the image. Stage 1 of
`docs/display-render-wait-design.md` built it as mechanism N10 of
`docs/display-driver-design.md`.

The storage table states that it can import with its optional `Import`
callback (`struct GraphicsStorageOps` in `execution.h`), and the core reports
feature bit 5 (`GRAPHICS_FEATURE_IMPORT`) from it. Without the callback the
core answers `OS_ENOTSUPPORTED`. The plain SHM table and the V3D hardware
library's copy of it have the callback. Import attaches the token
(`SHMAttachToken`), maps all of it for reading and writing, and returns a
storage record of the same kind as created storage. Every other callback
works on it unchanged: Bind maps it for the GPU, BeginCpu opens the service's
own CPU access on it, and Destroy releases the attachment and leaves the
other process's storage alone.

`GraphicsBufferImport` (`buffer.c`) runs the rules, in this order:

1. The session must be active, the service running and the creation ID not
   zero.
2. An ID at or below the last buffer creation ID is a retry. Created and
   imported buffers share that sequence. A retry with the same token, the
   same export ID and secret, returns the same buffer and size and attaches
   nothing, so it also works after the exporter revoked the token. Another
   token, or the ID of a created buffer, gives `OS_EPROTOCOL`. A
   `create_buffer` with the ID of an imported buffer gives `OS_EPROTOCOL`
   too.
3. The token must be an SHM token with a length from 1 to `MaxBufferBytes`,
   otherwise `OS_EINVALPARAMS`. The core checks this before any kernel call.
4. A token has one live import in the whole service. When any session,
   this one included, has a buffer with storage that was imported from a
   token with the same export ID, the import gives `OS_EBUSY`
   (`GraphicsFindImport`). The secret is not compared for this rule. A
   released buffer still counts while a job or a mapping keeps its storage.
   Once collection destroyed that storage, the token can be imported again.
   `create_mapping` answers a second mapping of a buffer with `OS_EBUSY` in
   the same way. A display image then has one importing session, and
   `open_progress` has one answer.
5. The imported bytes count against `MaxSessionBytes`, and the buffer takes
   a slot of the buffer table. The service makes no storage for them, but a
   mapping of them takes GPU addresses, and the session limit shares those
   out between sessions. A full table or session gives `OS_EBUSY`.
6. With feature bit 4 the session's progress record is made now, if it has
   none yet (see "Progress records" below). A failure gives the error of the
   storage callback.
7. Import checks what only the storage knows: the token's offset and length
   must be whole pages (`OS_EINVALPARAMS`), and the token must allow reading
   and writing (`OS_EPERMISSIONS`). Both checks run before the attach. Then
   the kernel checks the token itself: its receiver, its secret and whether
   it was revoked. A failed map releases the attachment again.

A failed import uses up no ID and no slot. A progress record made in step 6
stays with the session. The buffer keeps the token's export ID and secret
(`struct GraphicsBufferImport` in `resource_private.h`) while it has storage.
Retries compare them, the rule of step 4 and `open_progress` find the buffer
of a display image through them. Collection clears them when it destroys the
storage, so the secret does not stay in memory.

An imported buffer has no client view. `export_buffer_view` answers
`OS_ENOTSUPPORTED`, because the client maps the token it was given. Release,
session close and disconnect let go of the attachment once no job and no
mapping uses it, as for a created buffer. When the exporter revokes the
token, the attachment stays: the kernel keeps the pages until the service
lets go of them, so a job can never reach freed memory.

Imported storage has the CPU cache policy its owner gave it, which the
service cannot see. A session job does no cache work for it, as for every
buffer it does not name. `graphics.gr` therefore tells clients to import only
storage that needs no cache work. Display images on the Raspberry Pi 4 come
from the device pool, which is uncached. On the Raspberry Pi 5 they get the
policy of the scaler's DMA context, which has not been checked on a board. A
list job that names the imported buffer begins a device use of it, which does
the cache work if any is needed.

`testing/graphics` checks the rules: `graphics-import` (the core and the SHM
storage, with an exporter in its own security group),
`graphics-protocol-client-views` (the wire), `graphics-v3d-hardware-storage`
(the V3D library binds imported storage and a job uses it) and
`graphics-displaytest-gpu` (the board test program's GPU part).
`graphics-progress-record` checks the rule of step 4.
`testing/graphics/import_mutations.py` builds 26 faults and checks that the
tests see each one. `testing/graphics/progress_mutations.py` covers the rule
of step 4 together with the progress records.

## Progress records

Stage 2 of `docs/display-render-wait-design.md` (R1 and R2) lets another
process, the display module, see how far the jobs of a session have come,
without a message for each job. Stage 5 (R8) wakes a reader that waits on
the record. The core reports feature
bit 4 (`GRAPHICS_FEATURE_PROGRESS`) when the storage table has an `Import`
callback and client view callbacks (`__GraphicsHasProgressRecords` in
`private.h`). The plain SHM table and the V3D hardware library have both.

### The record

The record is one page of storage from the storage table's `Create`, made
just before the session's first import (`GraphicsProgressRecordMake` in
`progress_record.c`). On the Raspberry Pi it is device storage from the GPU's
DMA context, so every CPU mapping of it is uncached. The service opens CPU
access on it with `BeginCpu` once and keeps it open for the life of the
record. Its layout is `GraphicsProgressRecord_t` in
`ddk/graphics/progress_record_layout.h`, which a reader includes:

| Field | Meaning |
| --- | --- |
| `Version` | 1 (`GRAPHICS_PROGRESS_RECORD_VERSION`). |
| `Changes` | Grows by one after each change of the fields below. The futex word that readers wait on (see "Waking the readers" below). |
| `State` | `GraphicsProgressOpen`, `GraphicsProgressClosed` or `GraphicsProgressStopped`. |
| `SessionGeneration` | The generation of the importing session. |
| `AcceptedThrough` | The request ID of the newest accepted job. |
| `EndedThrough` | No job at or below it is pending: the request ID just below the lowest pending job, or `AcceptedThrough` when none is pending. Only grows. |

`GraphicsProgressRecordUpdate` stores the values. Admission calls it in
`__RecordJob`, after `LastSubmissionId` changed and before the submit is
answered. Progress calls it for every session after collection, next to the
check of waits, so the record and the waits read the same job table.
`GraphicsJobsEndedThrough` (`wait.c`) computes `EndedThrough` with the same
idea of a pending job as `wait_jobs` (`__JobPending`): a job is pending until
it is Complete, so a job held in Finishing is still pending, and a failed job
has ended. `wait_jobs` answers `OS_EOK` for a request ID exactly when it is at
or below `EndedThrough`. Nothing else changes which jobs are pending.

Each changed value is stored with release order, `AcceptedThrough` first,
and then `Changes` grows by one with release order. An update that changes
nothing counts no change. The service keeps the last stored values, the
state and the change count in the session (`struct GraphicsSessionProgress`
in `resource_private.h`), so it never reads the uncached page back. A smaller
`EndedThrough` would point at a fault of the core. It is not stored, and it
is logged once for each record.

### Waking the readers

Stage 5 (R8) lets a reader sleep until a job ends, instead of reading the
record on a timer. After a counted change in which `EndedThrough` or `State`
moved, `__CountChange` wakes every futex waiter on `Changes`, after the
values and `Changes` were stored. That is one wake system call for each
progress pass that ends a job, and one for `Stopped` and for the final state
of a closed session. A change of `AcceptedThrough` alone is counted and wakes
nobody, because no reader waits for a job to be accepted, so a submit costs
no system call. The end of a record that shows nothing new, as when `Stopped`
was stored before and no job ended since, wakes nobody either.

The wake uses a shared futex, without `FUTEX_FLAG_PRIVATE`. The kernel finds
a shared futex by the physical address of its page (`__GetFutexKey` in
`kernel/sync/futex.c`), so the wake reaches a reader that waits on its own
read-only mapping. Readers cannot write the record, so the service cannot
know whether one waits, and always wakes. `OS_ENOENT`, no waiter queued, is
the normal answer and is not logged. Any other failure is logged once for
each record (`WakeLog` in `struct GraphicsSessionProgress`) and changes
nothing else: the record holds the new values, and a waiting reader finds
them at its own deadline. The wake is the one system call the core makes
for the record, and it does not block.

The record lives until the session has closed:

1. Live from the first import on. A release of every imported buffer does
   not end it.
2. When the service stops (`GraphicsServiceDestroy`), every live record
   becomes `Stopped` at once, while jobs may still be pending. A retried
   destroy counts no new change. `Stopped` is final.
3. When a closing session has no job left and no storage charged
   (`GraphicsCloseResources`), `GraphicsCloseProgress` stores the final
   values and `Closed`, or keeps `Stopped` in a stopping service, then
   revokes every reader token, ends CPU access and destroys the storage. A
   failed step is tried again on the next collection, and the session stays
   closing meanwhile.

### open_progress

`GraphicsOpenProgress` (`progress_record.c`, wire operation 22) runs these
rules in order: the session lookup and its authentication, `OS_ENOTSUPPORTED`
without bit 4, `OS_EBUSY` for a closing session or a stopping service, then
`OS_ENOENT` when no session has a live import of the token's export ID or
when the secret differs. A live import is the one of rule 4 of "Imported
buffers". The reply is a token from the client view callbacks' `Export` with
`GraphicsClientViewRead` and the caller's principal as receiver: a token for
the whole page, for reading only, that only the caller's security group can
attach. The reply also holds the importing session's generation.

Each record has one reader entry for every session slot of the service
(`struct GraphicsProgressReader`, `ProgressReaders` in
`GraphicsResourceStorage`). A reader's entry sits at the index of its own
session slot, so every reader session gets a token of its own and no session
can take the place of another. A repeat by the same session returns the
same token without a new export. The close or disconnect of the reader's
session revokes its tokens on every record (`GraphicsCloseProgress`), and its
slot is freed only after every revoke succeeded. The end of a record revokes
every token for it. A reader keeps mappings it made before a revoke, and the
kernel keeps the page while they exist.

What it protects and what not: a reader gets its view from the service and
cannot write it, so no client can hand a reader a record of its own making.
The import is found by the export ID, and the secret must match, but the
kernel gives every grant token the same secret today (the TODO in
`kernel/handles/grants.c`). Until that changes, any session that knows or
guesses an export ID gets a read-only view of the request IDs and the state
of the importing session. The record holds nothing else.

`testing/graphics` checks the rules: `graphics-progress-record` (the record
against `wait_jobs` after every submit and tick, the life of the record and
of its tokens, `open_progress` and the rule of one live import, with readers
that attach their tokens in their own security group) and
`graphics-protocol-client-views` (`open_progress` through the generated code).
`testing/graphics/progress_mutations.py` builds 29 faults and checks that the
tests see each one.
