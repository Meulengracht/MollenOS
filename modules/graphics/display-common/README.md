# display-common

display-common serves the display contract
(`protocols/contracts/display.gr` and `display_types.gr`) for one display
device. It holds the sessions, the outputs and their modes, the images, the
checks of a state, and the lists given to the hardware. It has no hardware
code. A display module links it and supplies a backend: the calls that reach
the hardware, and the reports that come back from it. No module links it yet.
The design is in [the display driver design](../../../docs/display-driver-design.md),
sections 6, 8 and 12 (mechanisms N5 and N6).

It is the display side of the split the graphics modules use: a common part
with no hardware (this library, like `modules/graphics/common`), hardware
libraries, and a module that links them.

## Files

| File | What it holds |
| --- | --- |
| `include/display/types.h` | The native forms of the contract's values, and the limits (`DISPLAY_MAX_*`). |
| `include/display/backend.h` | The backend calls, the control check and the event senders. |
| `include/display/service.h` | The calls of the service, one for each contract call, and the two backend reports. |
| `include/display/protocol.h` | Attaching the contract to a Gracht server, the disconnect callback and the Vali authentication. |
| `private.h` | The tables of sessions, images and outputs. |
| `service.c` | Creating and destroying the service, disconnects, and retrying work that failed. |
| `session.c` | Opening, finding and closing sessions, and the one control session. |
| `image.c` | Creating and releasing images, the checks of an image description, and the count of lists that show an image. |
| `state.c` | Output and mode queries, `check_state`, `apply_state`, `present`, and the reports of the backend. |
| `protocol.c` | The binding to the server, authentication, the capability control check and the event senders. |
| `requests.c` | The Gracht handlers. They copy the wire values and call the service. |

## How a module uses it

All calls must come from one serialized executor, the module's event loop.
display-common takes no lock.

1. Fill a `struct DisplayDeviceInfo` with the device's identity and limits.
   `Formats` holds a bit for each format the scaler reads
   (`DISPLAY_FORMAT_BIT`), `StrideAlignment` the stride alignment of the
   scaler.
2. Create the service with `DisplayServiceCreate`, giving it the backend,
   the control check (`DisplayCapabilityControlCheck()`) and
   `DisplayProtocolEvents()`.
3. Attach the contract with `DisplayProtocolAttach` and
   `DisplayAuthenticateVali`, and set `DisplayProtocolDisconnected` as the
   server's disconnect callback.
4. When the hardware takes a list (the frame interrupt), call
   `DisplayServiceListTaken` with the list's sequence and the frame time.
   When a monitor is plugged in or out, call `DisplayServiceOutputChanged`.
5. After backend progress, call `DisplayServiceCollect` to retry work that
   failed before.
6. At the end, `DisplayProtocolDetach`, then `DisplayServiceDestroy` until it
   stops answering `OS_EBUSY`.

## The backend

`struct DisplayBackendOps` in `backend.h` has six calls:

- `DescribeOutput` and `DescribeMode` answer from the backend's own state.
  They never touch the hardware, because `check_state` uses them.
- `CreateImage` makes storage the scaler can read, of at least the size
  display-common asks for, and a grant token for it that only the caller
  may attach. `DestroyImage` revokes the token and frees the storage.
  display-common calls it only when scanout no longer reads the storage.
- `Apply` gives the hardware a new list for an output: a mode and one image,
  or nothing to turn the output off. `Present` gives a new list that shows
  another image in the mode the output has.

Each list has a sequence number, which grows by one for each list of an
output. The backend reports the sequence of the list the hardware took.

The control check (`struct DisplayControlCheck`) decides who may open a
control session. The module supplies it. Its answer is the answer to
`open`. display-common has one ready check, `DisplayCapabilityControlCheck`
(mechanism N8). It allows a caller that holds the manifest capability
`display-control` (`CAPABILITY_DISPLAY_CONTROL`) and answers
`OS_EPERMISSIONS` to any other caller. `DisplayAuthenticateVali` puts the
capabilities the kernel reported for the sender into
`DisplayCaller.Capabilities`. The check trusts that field, so a module that
uses the check must also authenticate with `DisplayAuthenticateVali`. No
manifest gives the capability yet.

## Rules display-common keeps

- At most one control session. A session without control may call
  `get_output`, `get_mode` and `close`, and nothing else.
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
  gets a list that turns it off. If the backend refuses that list, the
  session stays closing and keeps control. Another `close`, or
  `DisplayServiceCollect` after a disconnect, tries again.
- A session that ended while scanout still reads its images keeps its slot
  until the storage is freed.

Waiting for rendering before an image is shown (mechanism N15) is not part
of version 1. A later version adds it, with a feature bit in
`DisplayDeviceInfo.Features` and a higher version in `open`.

## Tests

The host tests are in `testing/graphics/display`. They build this library,
the real Gracht runtime and the generated code of the contract, with a test
backend, and call the service through the generated client code over
sockets. BUILDING.md describes the runs under "Display contract and
display-common".
