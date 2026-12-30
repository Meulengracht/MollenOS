# display-common

display-common serves the display contract
(`protocols/contracts/display.gr` and `display_types.gr`) for one display
device. It holds the sessions, the outputs and their modes, the images, the
checks of a state, and the lists given to the hardware. It has no hardware
code. A display module links it and supplies a backend: the calls that reach
the hardware, and the reports that come back from it. `bcm-display` drives the
Raspberry Pi with it, `fb-display` shows images on the framebuffer that the
firmware set up, and `virtio-gpu` drives a VirtIO-GPU PCI device.
The design is in [the display driver design](../../../docs/display-driver-design.md),
sections 6, 8 and 12 (mechanisms N5 and N6). The wait on rendering is in
[the render wait design](../../../docs/display-render-wait-design.md)
(mechanisms R4 to R7). The session handle, which ends the session of a client
that is gone, is in
[the session end design](../../../docs/display-session-end-design.md)
(mechanisms E2 and E3). The console session is in
[the console design](../../../docs/display-console-design.md) (mechanisms C1
to C4).

It is the display side of the split the graphics modules use: a common part
with no hardware (this library, like `modules/graphics/common`), hardware
libraries, and a module that links them.

## Files

| File | What it holds |
| --- | --- |
| `include/display/types.h` | The native forms of the contract's values, and the limits (`DISPLAY_MAX_*`). |
| `include/display/backend.h` | The backend calls, the render source calls, the session handle calls, the control check and the event senders. |
| `include/display/service.h` | The calls of the service, one for each contract call, and the reports of the backend and the module's worker. |
| `include/display/protocol.h` | Attaching the contract to a Gracht server, the disconnect callback and the Vali authentication. |
| `private.h` | The tables of sessions, images and outputs. |
| `service.c` | Creating and destroying the service, disconnects, closed session handles, and retrying work that failed. |
| `session.c` | Opening, finding and closing sessions, the one control session, the one console session, and the session handle of each session. |
| `image.c` | Creating, sharing and releasing images, the checks of an image description, and the count of lists that show an image. |
| `state.c` | Output and mode queries, `check_state`, `apply_state`, `present`, the lists of each output (held presents included), and the reports of the backend. |
| `console.c` | The state that the console session stores for each output, the rule of when it is on the screen, and `update_rows`. |
| `render.c` | `attach_render_source`, `present_rendered`, and the reports that finish them: the module's report of an attach, and the worker's check of held presents. |
| `protocol.c` | The binding to the server, the module lock around each request, authentication, the capability checks and the event senders. |
| `requests.c` | The Gracht handlers. They copy the wire values and call the service with the module lock held. |

## How a module uses it

Every call is made with the module lock held. The requests of the contract take it
themselves, before they reach the service, and release it before they answer
(`DisplayRequestBegin` and `DisplayRequestEnd` in `protocol.c`). The module takes it
around its own calls. So nothing else runs in the service or in the backend while a
request does, also while a backend call sleeps, as a mode switch does. A request that
waited for the lock while the module detached the contract is refused, and so is every
later one (`OS_ENOENT`). A client can send until the process of the module ends.

The events are sent with the lock held, so the lists and the images do not change during
the send. A send never waits for the client. When the client's ring is full, the runtime
keeps the event and sends it later, so the other display requests are not held up.

1. Fill a `struct DisplayDeviceInfo` with the device's identity and limits.
   `Formats` holds a bit for each format the scaler reads
   (`DISPLAY_FORMAT_BIT`), `StrideAlignment` the stride alignment of the
   scaler.
2. Create the service with `DisplayServiceCreate`, giving it the backend,
   the control check (`DisplayCapabilityControlCheck()`), the session handle
   calls and `DisplayProtocolEvents()`.
3. Attach the contract with `DisplayProtocolAttach`, `DisplayAuthenticateVali`
   and the module lock, and set `DisplayProtocolDisconnected` as the server's
   disconnect callback.
4. When the hardware takes a list (the frame interrupt), call
   `DisplayServiceListTaken` with the list's sequence and the frame time.
   When a monitor is plugged in or out, or the list of modes of an output changed,
   call `DisplayServiceOutputChanged`.
5. A module with render source calls also calls
   `DisplayServiceRenderProgress` with the monotonic time from its worker,
   before `DisplayServiceCollect`. When `PresentHeld` is called, it wakes
   the worker. While `DisplayServiceRenderWaiting` answers true, the worker
   keeps a timer and calls it again. When an attach that `Attach` started
   has ended, it calls `DisplayServiceRenderSourceDone`.
6. When the kernel reports the resource ID of a closed session handle
   (`OSHandleReadCleanup`), call `DisplayServiceSessionHandleClosed` with it.
7. After backend progress, call `DisplayServiceCollect` to retry work that
   failed before.
8. At the end, `DisplayProtocolDetach`, then `DisplayServiceDestroy` until it
   stops answering `OS_EBUSY`.

## The backend

`struct DisplayBackendOps` in `backend.h` has eleven calls. `UpdateRows` and
the `SetCursor`/`MoveCursor` pair are optional. The other eight are required:

- `DescribeOutput` and `DescribeMode` answer from the backend's own state.
  They never touch the hardware, because `check_state` uses them. The backend
  gives every list of modes a number that is not zero, and a new list gets
  another one.
- `CreateImage` makes storage the scaler can read, of at least the size
  display-common asks for, and a grant token for it that only the caller
  may attach. `DestroyImage` revokes the token and frees the storage.
  display-common calls it only when scanout no longer reads the storage and
  the shared token of the image is revoked.
- `ShareImage` makes a second grant token for the storage of an image, for
  reading and writing, that any process can attach (receiver Any during
  bring-up, Q14 of the display driver design). The graphics service imports
  it, so the GPU can render into the image. `UnshareImage` revokes it.
  display-common keeps the token and asks for at most one per image.
- `Apply` gives the hardware a new list for an output: a mode and one image,
  or nothing to turn the output off. `Present` gives a new list that shows
  another image in the mode the output has. An `Apply` with another mode than
  the output has stops the output and starts it again. When the start fails, the
  backend calls `DisplayServiceOutputStopped` and then answers with the error.
- `UpdateRows` is for a backend that copies images to the screen. The console
  session changed rows of the image that the output shows, and the backend copies
  them, now or later. A backend whose scaler reads the image itself leaves the call
  out (see "The changed rows of the console image" below).
- `SetCursor` and `MoveCursor` are optional and must be both NULL or both set.
  When set, display-common sets bit 2 of `Features` (`DISPLAY_FEATURE_CURSOR`).
  `SetCursor` shows a 64x64 linear `ARGB8888` image (stride 256, offset 0,
  hotspot below 64) on an output, or hides it when `cursor` is NULL.
  `MoveCursor` moves the active cursor of the session on that output. While a
  cursor is visible, its image keeps one use count so `release_image` does not
  free the storage until the cursor is replaced, hidden, or the session ends.

Each list has a sequence number, which grows by one for each list of an
output. The backend reports the sequence of the list the hardware took.

`struct DisplayBackend` also has `RenderSources`, the render source calls
(`struct DisplayRenderSourceOps`). They are optional. A backend without
them has no feature bit 0, and `attach_render_source` and
`present_rendered` answer `OS_ENOTSUPPORTED`. A backend with them must set
all four:

- `Attach` records that an image should get a render source: the progress
  record of the graphics session that imported the image's shared token. It
  gets the image's key, the graphics device and the shared token, and must
  not wait. The module does the work that waits without the module lock (find
  the graphics driver, `open_progress`, attach and map the record) and then
  reports the result with `DisplayServiceRenderSourceDone`.
- `Read` gives the current values of a source: the change count, the state,
  the generation of the importing session, `AcceptedThrough` and
  `EndedThrough`. It reads mapped memory and does not wait.
- `Destroy` unmaps a source. display-common calls it once for each source,
  when the image's storage is freed, when the source failed, or at once for
  a report about an image that is gone.
- `PresentHeld` tells the module that `present_rendered` held a present.
  Nothing else tells the module of it, and the first check of a held present
  is the one that starts its deadline, so the module wakes its worker. It
  must not wait. bcm-display added it in stage 4 of the render wait design.

The control check (`struct DisplayControlCheck`) decides who may open a
control session (`Check`) and the console session (`CheckConsole`). The module
supplies both. The answer is the answer to `open`. display-common has them ready
in `DisplayCapabilityControlCheck` (mechanisms N8 and C1). A control session
needs the manifest capability `display-control` (`CAPABILITY_DISPLAY_CONTROL`),
and the console session needs `display-console` (`CAPABILITY_DISPLAY_CONSOLE`).
Neither one stands in for the other, and a caller without the right one gets
`OS_EPERMISSIONS`. `DisplayAuthenticateVali` puts the
capabilities the kernel reported for the sender into
`DisplayCaller.Capabilities`. The check trusts that field, so a module that
uses the check must also authenticate with `DisplayAuthenticateVali`. The
manifest of the display board test (`testing/target/displaytest`) gives
`display-control`. Only the manifest of syslogd gives `display-console`.

## The session handle

Every session is tied to a handle that its client holds, so the session
ends when the client is gone (`docs/display-session-end-design.md`). The
module supplies the calls (`struct DisplaySessionHandleOps`), as
display-common makes no OS call itself. `DisplayServiceCreate` refuses a
service without both:

- `Create` makes a resource of the module's registration with the kernel's
  handle service, a single-use grant token of it that only the caller's
  security group can import, and closes the module's own first reference.
  The token then holds the resource until the client imports it.
- `Revoke` revokes the token. A token the client never imported lets go of
  the resource. A token the client imported is used up, and the revoke
  frees only the token: the client's handle stays.

The rules:

- A new session gets its handle at `open`, after every check, so a refused
  open makes none. A failed `Create` fails the open, is logged, and leaves no
  session. The session slot keeps the resource ID and the token.
- The reply of `open` carries the token. A repeated open returns the same
  session and the same token. The module closed its own reference of the
  resource at the first open, so it cannot make a second token. A client
  that lost the reply imports the token then. For a client that imported it
  already, a second import fails with `OS_ECANCELLED` and its handle stays.
- A token that cannot be encoded for the reply closes its session again
  (`requests.c`), as that session would never end with its client.
- The token is revoked once, when the session ends: `close`, a disconnect,
  a closed handle and the end of the service. A session that stays closing
  keeps its token until the close succeeds. A failed revoke is logged, and
  the kernel disables the token when the module's process ends.
- When the client closes the handle, or its process ends, the kernel
  reports the resource ID to the module, and the module calls
  `DisplayServiceSessionHandleClosed`. It ends the open or closing session
  with that ID as `DisplayServiceDisconnect` ends one: held presents are
  dropped, the outputs go off, the images are released, the token is
  revoked, and the client gets no event. A closing session tries again to
  turn its outputs off and stays closing when that fails. An ID that no open
  or closing session has answers `OS_ENOENT` and logs nothing: a client that
  closed its session before its handle is the normal case, and so is the ID
  of a token that `close` revoked before the client imported it.

## The console session

A session opened with flag bit 1 is the console session. Its picture is on the
screen while no control session decides what the output shows. It is made for the
system log, and syslogd opens it.

- One console session can exist, next to the control session. The two flags
  together are refused with `OS_ENOTSUPPORTED`.
- It may call `get_output`, `get_mode`, `create_image`, `release_image`,
  `apply_state`, `update_rows` and `close`. Every other call answers `OS_EPERMISSIONS`. It can
  have two images (`DISPLAY_CONSOLE_IMAGES`).
- Its `apply_state` is checked like any other and then stored for the output: the
  mode, the number of the list of modes, and the image. The answer is `OS_EOK`
  whether the state is shown now or later.
- The rule is in one function, `DisplayConsoleIsDue`: a state is stored that is not
  on the output, its session is open, and no control session decides what the
  output shows. A control session decides from its first `apply_state` on, until
  it ends (`ControlledBy` of the output). An output it turned off stays off.
- `DisplayConsoleShow` gives the list of a state that is due, through `Apply`. It
  runs when the state is stored, when a session ends, and in
  `DisplayServiceCollect`. While a list of the output is not taken yet, the state
  waits for the next collect.
- When the control session ends with a picture on the screen, the list of the
  console takes the place of the list that turns the output off. In the same mode
  the output is not stopped.
- The list of the console is a list of the console session with an image of that
  session. So `presented`, `released` and the use counts work as for every list.
- A state from an older list of modes is dropped when it would be shown, with a
  notice in the log. What is on the screen stays. The console session applies a new
  state after `output_changed`.
- A failed start of a control session's mode stops the output and leaves it off.
  The client got the error and may apply again, so that session decides about the
  output from then on, and the console returns when it ends.
- An error in the console session's own `apply_state` is its answer, and the state
  is not stored. The one before stays when the output still shows it, and is
  dropped when the output stopped.
- An error after the answer, when a control session ended, is logged. The output
  is off then. The state is tried again when the next control session ends, or when
  the console session applies a state. The worker does not repeat it, as a start
  that fails can hold the module lock for seconds.
- A state of the console session for OFF drops the stored state. It turns the
  output off only when that shows the console. The end of the session, and the
  release of the image, drop the state too.

## The changed rows of the console image

The console session draws into its image while it is on the screen. That is enough
when the scaler reads the image. A backend that shows a copy has to hear what changed.
It supplies `UpdateRows`, and display-common then sets bit 1 of `Features`
(`DISPLAY_FEATURE_UPDATE_ROWS`). The console session looks at the bit and names the rows
it drew with `update_rows` (18).

The call has no answer, so its sender never waits. `DisplayImageUpdateRows` checks it and
calls `UpdateRows` for each output that has the image on the screen:

- Without `UpdateRows` in the backend the call is dropped, and that is no error.
- Only the console session may send it. The rows must lie inside the image, and there
  must be at least one.
- The image must be the one of the list that the hardware took last. A list that is
  still pending does not count, as the backend copies the whole image when it shows it.

A refused call is only logged. syslogd draws each line of the log and names its rows, so a
line for every refusal would make the next refusal. A call that comes after the image left
the screen is normal and gets no line in a normal build. All other refusals together get
one warning in the life of the module.

## Rules display-common keeps

- At most one control session. A read-only session may call
  `get_output`, `get_mode` and `close`, and nothing else. The console session is
  described above.
- Sessions and images are named by a slot and a generation. A slot that is
  used again gets a new generation, so an old reference never names a new
  object. Repeated creates and presents with the same ID return the first
  answer, as `display.gr` describes.
- An image is checked when it is made and again each time it is shown:
  format in the device's list, linear layout, stride at least width times
  4 bytes and a multiple of the alignment, and offset plus stride times
  height within the storage. To be shown, it must also have the size of the
  mode.
- `check_state` makes no backend call that reaches the hardware.
- A state names the list its mode index belongs to (`ListNumber`). A state with
  another number than the output has is refused with `OS_ENOENT`, for sessions of
  every version. A state that turns the output off has the number 0.
- An output that the backend reports as stopped has no list any more. Its images
  are released, no list is pending, and a present is refused until the next
  `apply_state`.
- `present` and `present_rendered` are refused with `OS_EINVALPARAMS` unless the
  newest list of the output shows an image of the same session.
- One list from a client at a time on an output. While the hardware has not
  taken it, `apply_state` and `present` answer `OS_EBUSY`.
- `presented` is sent when the backend reports that the hardware took the
  list. `released` is sent when the backend reports a later list as taken on
  every output that showed the image. A presentation is no release.
- Each image counts the lists that may still read it. Its storage is freed
  only when that count is zero and the client released the image, also when
  the client closed its session or went away. The storage is freed exactly
  once.
- When the control session ends, every output that shows one of its images
  gets the list of the console, or a list that turns it off when no console state
  can be shown. If the backend refuses that list, the
  session stays closing and keeps control. Another `close`, or
  `DisplayServiceCollect` after a disconnect, tries again.
- A session that ended while scanout still reads its images keeps its slot
  until the storage is freed.
- `share_image` gives each image one shared token, and a repeat gives the
  same token. Only a control session may ask. `release_image`, `close` and a
  disconnect revoke the token at once, also while scanout still reads the
  image. A revoke that fails is logged, and `DisplayServiceCollect` tries
  again. The storage is never freed while its shared token works.

`share_image` (operation 14) is stage 1 of the render wait design. It is
part of version 1 and needs no feature bit, because every display-common
service has it: `DisplayServiceCreate` refuses a backend without
`ShareImage` and `UnshareImage`.

## Versions and the wait on rendering

`open` accepts every version from 1 (`DISPLAY_FIRST_VERSION`) to 3
(`DISPLAY_COMMON_VERSION`), and `get_device` reports 3 as `CommonVersion`.
Version 3 adds the token of the session handle to the reply of `open`. The
reply has it for every version, so a client must be built with the contract
of version 3 to read the reply.
The session keeps the version its client named. A repeated open with another
version answers `OS_EPROTOCOL`, as one with other flags does. Version 1
clients work as before. Only a session of version 2 may call
`attach_render_source` (15) and `present_rendered` (16), and only such a
session can get the event `render_source_ready` (17). A session of version 1
gets `OS_ENOTSUPPORTED` from both calls. Bit 0 of `Features`
(`DISPLAY_FEATURE_RENDER_WAIT`) is set when the backend has render source
calls. Without it both calls answer `OS_ENOTSUPPORTED` in every session. A
module leaves `Features` zero: `DisplayServiceCreate` refuses another value.

The rules (stage 3 of the render wait design):

- An image gets a render source with `attach_render_source`, after
  `share_image`. Only a control session may ask, and the image must have its
  shared token. The call starts `Attach` and answers. The result comes as
  `render_source_ready`. A repeat for the same device while the attach runs
  or after it succeeded answers `OS_EOK` and starts nothing. Another device
  answers `OS_EPROTOCOL`. After a failed attach the image can be attached
  again.
- `present_rendered` reads the source in the request: one call of `Read`, no
  system call. Render point zero shows the image as `present` does and needs
  no source. A point at or below `EndedThrough` is shown at once. A point
  above `AcceptedThrough` answers `OS_EINVALPARAMS`. A session state other
  than Open (Closed, Stopped or unknown) shows the image at once, as its
  jobs may never end. Otherwise the present is held and answered, and the
  module hears of it through `PresentHeld`.
- No request waits. A held present is a list in the state
  `DisplayListWaitingRender`. It counts as the output's list that was not
  taken yet, so `present`, `present_rendered` and `apply_state` on the output
  answer `OS_EBUSY` meanwhile. Its image counts one more use at once, so
  `release_image` does not free the storage. It has no sequence: it gets the
  next one only when it is given to the backend, so the sequences keep no
  gap. `DisplayServiceListTaken` never matches it. A repeat of the held
  present answers `OS_EOK`.
- `DisplayServiceRenderProgress(now)` checks every held present. It gives it
  to the backend's `Present` when `EndedThrough` reached the point, when the
  state is not Open, or when 2 seconds (`DISPLAY_RENDER_DEADLINE_NS`) passed
  since the first call that saw it. display-common learns the time only
  there, so the deadline counts from that call. A present shown before its
  jobs ended logs one warning for each image.
- A source whose reading names another session generation than the attach
  reported is broken. It is logged, every held present of the image is given
  at once, the source is destroyed, and the image has no source until a new
  attach.
- A held present that the backend refuses is dropped and logged. The image
  use ends, which sends `released` when no other list shows the image.
- `close`, a disconnect and the end of the service drop the session's held
  presents first, before any list that turns an output off. They never reach
  the backend.
- A held present of an image the client released is shown when ready, gets
  no `presented`, and keeps the storage and the source until a later list is
  taken.
- `DisplayServiceRenderWaiting` tells the worker whether a present is held,
  the earliest deadline (zero for a present no check has seen yet) and the
  source and change count of that present. A later stage (R8) waits on the
  record's change count with it.

## Tests

The host tests are in `testing/graphics/display`. They build this library,
the real Gracht runtime and the generated code of the contract, with a test
backend, and call the service through the generated client code over
sockets. `display-renders` covers the wait on rendering with a fake render
source in the test backend. `display-handles` covers the session handle with
the fake handles of `handles.c`, which answer as the kernel's handle service
does. `display-console` covers the console session next to a control session, and
`display-no-console` compares a run without one with a trace that was recorded
before the console session existed. The cases of `update_rows` are in
`display-console`, with a test backend that has `UpdateRows`. BUILDING.md describes the runs under "Display contract and
display-common" and "Display session handles".
