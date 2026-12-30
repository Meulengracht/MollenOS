# Raspberry Pi firmware driver

On the Raspberry Pi 4 some board parts belong to the VideoCore firmware: the
GPIO expander with lines such as `SD_PWR_ON` and `VDD_SD_IO_SEL`, and clocks
such as EMMC2. The ARM cores reach them only through the mailbox. This driver
binds to the mailbox (`brcm,bcm2835-mbox`, `mailbox@7e00b880`) and offers both
to deviced, through the GPIO contract (`protocols/contracts/gpio.gr`) and the
clock contract (`protocols/contracts/clock.gr`). deviced then switches them
for other devices. How deviced uses a controller driver is described in
[docs/device-controllers.md](../../../docs/device-controllers.md).

The driver also serves the platform firmware contract
(`protocols/contracts/firmware.gr`). Its one request tells the firmware to
stop driving the display. deviced sends it only for the driver of the display
scaler, see "Display stop request" below.

The manifest `rpi-firmware.yaml` matches the mailbox compatible and asks only
for `deviceio-access`. The message buffer comes from the device's DMA context,
which needs no capability.

The manifest also holds what deviced must know about this firmware, because
deviced itself knows no Raspberry Pi names:

- `controller-compatibles` lists the children of the firmware node that this
  driver serves: `raspberrypi,firmware-gpio` and
  `raspberrypi,firmware-clocks`. deviced finds the firmware node through its
  `mboxes` property and uses only these children. A Compute Module 4S has a
  second GPIO controller below the firmware node,
  `brcm,bcm2835-virtgpio`, which this driver does not serve.
- `clock-routes` has one route: clock 51 of the BCM2711 `cprman` node is
  firmware clock 12 (EMMC2). Vali has no cprman driver, so the SD host's
  clock reaches this driver through the route. Boards without a
  `brcm,bcm2711-cprman` node, such as the Pi 5, skip it.

How deviced uses these keys is described in
[docs/device-controllers.md](../../../docs/device-controllers.md).

## Files

| File | Job |
| --- | --- |
| `device.c` | The block type of the mailbox device, its hooks and its GPIO, clock and firmware tables of chip functions for the shared controller host in `modules/platform/common`, and `PLATFORM_CONTROLLER_MODULE`. The host keeps the device list, the serving state, the setup and teardown order, the controller enable and disable and the serve lock of each device, and supplies the module entry points, the driver contract handlers and the request handlers. |
| `firmware.c` | The register window, the DMA context and message page, and the board information, as steps the host calls. |
| `mailbox.c` | One message out on MAIL1, its answer back on MAIL0, under a deadline. |
| `property.c` | Writes a one-tag request into a message slot and checks the answer. |
| `gpio.c`, `clock.c`, `display.c` | The GPIO, clock and display services. |
| `log.c` | Failure texts and the rate-limited error line. |

## Setup and teardown

Setup runs when deviced registers the device. The shared controller host
(`modules/platform/common/controller-host.c`) runs the steps in this order.
The driver's block type selects two options of the host:
`PlatformControllerStartDma` (steps 3 to 5) and
`PlatformControllerEnableEachKind` (step 9).

1. `DevicePrepare`.
2. `DeviceGetResources`. The first window must be memory and at least 0x40
   bytes long. Then `DeviceIoAcquire` maps it.
3. `DMAOpen` with a 4 GiB address limit, because the firmware takes a 32-bit
   address.
4. `DMAAllocate` of one page as one 16-byte aligned segment. The page is cut
   into 64-byte message slots. MAIL0's "has data" interrupt is switched off
   (the driver polls) and old answers left in MAIL0 are read and dropped.
5. `DeviceStart`.
6. The firmware revision, board model, board revision and ARM memory are read
   and logged in two NOTICE lines, for example
   `RPI-FW 12: firmware revision 0x... (...), board model 0x00000000, board revision 0x00c03111`.
   The firmware revision is the first call and proves that the transport
   works. If it fails, setup stops. The other three are only for the log.
   Firmware for BCM2712 (Raspberry Pi 5, Compute Module 5) no longer has the
   board tags and answers them with buffer code 0x80000001. Raspberry Pi
   moved that information to the device tree. When the firmware refuses one
   of these tags (buffer code 0x80000001, or tag code bit 31 clear), the
   driver writes one NOTICE line, prints the value as `not given` and goes
   on. Any other failure, such as a deadline or a broken answer, still
   stops setup.
7. The gpio, clock and firmware protocols are registered with the module's
   IPC server.
8. The device starts serving requests.
9. `DeviceControllerEnable(GPIO | CLOCK | FIRMWARE)`. deviced may send a
   request before this returns, which is why the device already serves. When
   the device tree has nothing of one kind behind the mailbox (`OS_ENOENT`),
   each kind is tried on its own. A missing one is logged and the others are
   kept. The firmware kind needs only the firmware node, which names the
   mailbox in `mboxes`.

Teardown runs when the module stops (`OnUnload`, from the driver contract's
`stop` or from `exit`), and after a failed setup. It undoes this, and each
step runs once:

1. `DeviceControllerDisable` for the enabled kinds. `OS_EBUSY` means another
   device still holds a clock or a line. The device then keeps serving and
   stays on the device list. `OS_ENOENT` means deviced already ended the
   controller by itself, for example because it removed the device or found
   the driver gone. Nothing is left to disable then, so the driver treats it
   as done and goes on with the next step.
2. The device stops serving. A running request finishes first.
3. The page is freed, the DMA context closed, the register window released,
   then `DeviceStop`. The page stays while the firmware still owes an answer
   (see below), since it may still write into it.

A step that fails is logged and ends the teardown, and the device keeps what
was not released. Nothing tries again, except that the module stop makes one
more attempt for a device whose setup failed and whose teardown did not
finish: a setup whose first call ran into its deadline keeps the page, and
the stop frees it when the late answer has come by then. The driver contract
has no call that removes a single device.

A failed setup goes through the same teardown, so only what was set up is
released. A cleanup-only DMA context from a failed `DMAOpen` is closed too.

## Mailbox protocol

A property message is a list of 32-bit words in the shared page:

| Offset | Request | Answer |
| --- | --- | --- |
| 0x00 | total size in bytes | unchanged |
| 0x04 | 0 | 0x80000000 on success, 0x80000001 for a parse error |
| 0x08 | tag id | unchanged |
| 0x0C | value buffer size | unchanged |
| 0x10 | 0 | bit 31 set when the tag was handled, answer length in bits 0-30 (see below for the GPIO tags) |
| 0x14 | request values | answer values |
| end | 0 (end tag) | |

The driver waits until MAIL1 status (0x38) has bit 31 clear, then writes the
slot's device address with channel 8 in the low 4 bits to MAIL1 (0x20). It
then waits until MAIL0 status (0x18) has bit 30 clear and reads MAIL0 (0x00).
The word must be the one it wrote. Every register access is 32 bits wide. A
write barrier comes before the MAIL1 write, a read barrier after the matching
MAIL0 read, and only then is the slot read. One call runs at a time under the
firmware's `CallLock`.

### Deadline and polling

Each call that serves a GPIO or clock request has 20 ms
(`RPI_MAILBOX_CALL_DEADLINE_US`) from its start to the answer, both waits
together. A property call normally takes well under a millisecond, and a few
milliseconds for a clock change. deviced gives each of these requests 1000 ms
(`DM_CONTROLLER_CALL_DEADLINE_MS`). Setting a GPIO direction and raising a
clock rate take two calls each, so the worst case is 40 ms and 960 ms are
left for IPC and scheduling.

The display stop call has 3 seconds (`RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US`),
and deviced waits 3500 ms for that request
(`DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS`). On a Pi 4 with a screen on HDMI1
(2026-12-20) the firmware had a picture up and did not answer the stop
within 20 ms. It then answered nothing for at least 240 ms more, so the next
two clock requests (the SD card's and the display's) timed out too. With no
screen at boot the same call was answered within 20 ms. Linux (branch
rpi-6.12.y) waits 3 seconds for every firmware call and does not retry.
While the stop waits, the mailbox device's serve lock and `CallLock` are
held, so every other request to this device waits until the stop has its
answer. The driver has this one device. An
answered stop writes one NOTICE line with the time the firmware took, for
example `RPI-FW 7: the firmware answered display stop tag 0x00030066 after 250 ms`.

The calls of setup (step 6 above) have one second each
(`RPI_MAILBOX_SETUP_DEADLINE_US`). No request of deviced waits for setup, so
the 1000 ms do not limit them. Right after boot the firmware can be slow: on
the Compute Module 5 the first call got no answer within 20 ms in two boots
(2026-12-13 and 2026-12-14). The driver then gave the device up, no firmware
clock had an owner, and the V3D module and the scaler never started. Linux
(branch rpi-6.12.y) waits 3 seconds for every firmware call
(`rpi_firmware_transaction` in `drivers/firmware/raspberrypi.c`).

The status is read every 10 us with a busy wait for the first 1 ms of a call.
After that the job sleeps 1 ms between reads, so a slow firmware does not hold
a CPU. The SDHCI driver polls the same way (busy first, then sleep).

### Stale and late answers

Every call takes the lowest free 64-byte slot of the page, and each slot has
its own address. A call that times out after its message went out marks its
slot as waiting. The firmware may still write into that slot and answer it,
so the slot is not used again until its answer has been read. A late answer
therefore names a slot that no later call uses, and it can never be taken for
the answer of a later call.

Answers are drained (read until MAIL0 is empty, at most 16 words) at setup,
before the first call, and before a call whenever a slot waits. An answer for
a waiting slot frees it. Anything else is dropped with a warning. While a call
waits, an answer for a waiting slot frees that slot and the wait goes on. Any
other word fails the call with `OS_EPROTOCOL`, and the call's slot waits too.
If all 64 slots wait, calls fail at once with `OS_EBUSY`.

## Error mapping

| Failure | Result |
| --- | --- |
| MAIL1 stays full until the deadline (nothing was sent) | `OS_ETIMEOUT` |
| Writing the message word to MAIL1 fails | the error of the register write |
| No answer before the deadline | `OS_ETIMEOUT` |
| MAIL0 word for another channel or another address | `OS_EPROTOCOL` |
| Every slot waits for a late answer | `OS_EBUSY` |
| Buffer code 0x80000001, the firmware could not parse the request | `OS_EDEVFAULT` |
| Any other buffer code | `OS_EPROTOCOL` |
| Tag code bit 31 clear on a clock or information tag | `OS_EPROTOCOL` |
| Answer length longer than the value buffer (reading it would go past the buffer), on any tag but display stop | `OS_EPROTOCOL` |
| `gpio` field of a GPIO answer not 0 after the call | `OS_EDEVFAULT` |
| Clock state with bit 1 set, the firmware has no such clock | `OS_ENOENT` |
| Clock answer for another clock id | `OS_EPROTOCOL` |
| Rate in a set clock rate answer below the asked rate | `OS_EDEVFAULT` |
| Line above 7, clock id outside 1 to 16, level above 1, unknown direction, minimum rate of 0 or above 0xFFFFFFFF | `OS_EINVALPARAMS`, nothing is sent |
| Request for a device that is not serving | `OS_ENOENT` |

No firmware call gives `OS_ENOTSUPPORTED`. deviced and the drivers above it
read that code as "the operation does not exist", for example an SD card
supply that is always on. A tag the firmware did not answer says nothing like
that, so it is `OS_EPROTOCOL`.

Four things are not failures, because Linux does not treat them as such:

- Tag code bit 31 clear on a GPIO tag. Linux checks only the buffer code after
  a property call and never reads the tag code. Its GPIO expander driver then
  needs the `gpio` field to read 0. The driver does the same: the buffer code
  must be 0x80000000, and the `gpio` field alone decides. The real firmware
  of a Pi 4 left the tag code of set GPIO config at 0 on the second board run,
  while it set bit 31 for get GPIO config, the clock tags and the information
  tags. Without bit 31 the length bits mean nothing, so no length is checked,
  and the value words are read as the firmware left them. Each GPIO tag shows
  this once in a WARNING line, which every build prints:
  `RPI-FW: tag 0x00038043 answered with tag code 0x00000000 (bit 31 clear), deciding by the gpio field`.
  For a get, a cleared `gpio` field is success even if the firmware wrote no
  value. The caller then gets the request value of the field: level 0 from
  get state, and polarity 0 from get config. Linux's driver gets the same.
  The clock and information tags still need bit 31, since their answers have
  no field that says success.

- An answer length shorter than the fields the driver reads. Like Linux's
  firmware and GPIO expander drivers, the driver decides by the fields: a GPIO
  request worked when its `gpio` field reads 0, and a clock request by its
  clock id, state and rate fields. Fields the firmware did not write keep
  their request values. The length is shown once per tag in a NOTICE (trace
  level) line, `tag 0x... answered with N bytes, M expected`. That line only
  comes when bit 31 is set.
- Tag code bit 31 clear, or an answer length longer than the empty value
  buffer, on the display stop tag. See "Display stop request" below.
- A set clock state answer that shows the old state. Linux reads no state
  back, and its clock driver notes that the firmware does not really stop a
  clock that is switched off. It is shown once in a NOTICE line.

Each failed request writes one error line with the tag, the line or clock
number, the reason and the word that showed it. A line that repeats the last
one (same tag, number and reason) is held back for 10 seconds and counted, and
the next line written gives the count.

A rate of 0 is passed on with `OS_EOK`. It can mean either a stopped clock or
a clock the firmware does not have, and the rate tag cannot tell the two
apart. The clock contract allows 0 for a stopped clock. The clock state tag
does tell a missing clock (bit 1), and gives `OS_ENOENT` for it.

## Display stop request

On a Raspberry Pi the firmware drives the display from boot on. Before
Vali's display driver programs the scaler, the pixel valves and HDMI, the
firmware must stop. deviced forwards the display driver's
`DeviceDisplayStopFirmware` (`ddk/devices/display_firmware.h`) to this driver only
for the driver of a prepared scaler (`brcm,bcm2711-hvs` or
`brcm,bcm2712-hvs`).

The driver sends tag 0x00030066 (`RPI_FIRMWARE_NOTIFY_DISPLAY_DONE` in Linux)
with an empty value buffer: one call, under `CallLock`, with the 3 second
deadline of the display stop (see "Deadline and polling" above). Only the
buffer code decides: 0x80000000 is success.
The driver reads no value from the answer and keeps no record, so the request
is safe to repeat.

This is what Linux does. `vc4_drm_bind` (`drivers/gpu/drm/vc4/vc4_drv.c`)
sends the tag with no buffer and a size of 0, and only warns when it fails.
`rpi_firmware_property_list` (`drivers/firmware/raspberrypi.c`) checks the
transport and the buffer code, and reads neither the tag code nor the length
the tag answers with.

The first board runs (2026-12-19) answered the tag with buffer code success
in two ways that the clock tags would refuse:

- Pi 4: bit 31 of the tag code clear (tag code 0), as for set GPIO config.
- CM5: bit 31 set and an answer length of 4 bytes, while the request has
  room for none. The driver reads nothing past the empty value buffer.

Both count as accepted. Each is shown once in a WARNING line:
`RPI-FW 7: display stop tag 0x00030066 has tag code 0x00000000 (bit 31 clear), accepted as only the buffer code decides`
or
`RPI-FW 29: display stop tag 0x00030066 answered 4 bytes with room for 0, accepted as only the buffer code decides`.

A firmware that refuses the tag (buffer code 0x80000001) fails the request
with `OS_EDEVFAULT`, and one error line says "refused":
`RPI-FW 12: display stop tag 0x00030066 refused: firmware could not parse the request (0x80000001), error 24, 0 repeats not logged`.
Any other buffer code and a transport failure, such as the deadline, give the
same line with "failed". Whether to go on without the tag is the display
driver's choice.

## GPIO and clock requests

GPIO lines 0 to 7 are firmware GPIOs 128 to 135. The requests follow Linux's
`gpio-raspberrypi-exp.c`. Setting a direction reads the line's configuration
first to keep its polarity, then writes the direction, termination off and,
for an output, the level, in one request. Setting and reading a level are one
request each. Clock numbers are the firmware clock ids, passed through, so
clock 12 is EMMC2. A request for clock 12 can also stand for cprman clock 51,
through the manifest's clock route.

A minimum rate request (`set_min_rate`) makes a clock run at the asked rate or
faster, and never slower. The driver reads the rate first. When the clock
already runs at the asked rate or faster, nothing is written and the request
returns that rate. Otherwise the driver sends set clock rate with the asked
rate and returns the rate in the answer. That rate must be the asked rate or
more, or the request fails with `OS_EDEVFAULT`. Linux does not read that
answer, but the display driver relies on the clock being fast enough. Both
calls run under one hold of `CallLock`, so no other request changes the clock
between them. The firmware takes a rate as one 32-bit word, so a rate above
0xFFFFFFFF is refused. The rate tags have no "does not exist" bit: a clock the
firmware does not have reads 0, and the set then fails with `OS_EDEVFAULT`.

Nothing lowers a raised clock again. The driver keeps no record of who asked
for which rate, because the rule "only ever raise" needs none. The cost is
that a clock stays fast until the next boot, also after the device that asked
for it has stopped. Linux asks for these rates with `clk_set_min_rate` on the
firmware clocks of the scaler and of HDMI.

The value buffer sizes and pre-filled fields match Linux:

| Tag | Value buffer | Pre-filled |
| --- | --- | --- |
| Get GPIO config (0x00030043) | 20 bytes | gpio = 128 + line, the rest 0 |
| Set GPIO config (0x00038043) | 24 bytes | gpio, direction, polarity read before, termination 0, pull-up 0, level (0 for an input) |
| Get GPIO state (0x00030041) | 8 bytes | gpio, state 0 |
| Set GPIO state (0x00038041) | 8 bytes | gpio, level |
| Get clock state, set clock state, get clock rate | 12 bytes | clock id, state (or 0), disable_turbo 0 |
| Set clock rate (0x00038002) | 12 bytes | clock id, asked rate in Hz, disable_turbo 0 |
| Firmware revision, board model, board revision | 4 bytes | 0 |
| ARM memory | 8 bytes | 0 |
| Notify display done (0x00030066) | 0 bytes | nothing |

The request code word of every tag is 0, as in Linux. Linux leaves the words
it does not set as they happen to be on its stack. The driver clears them.

The chip functions behind the requests never call deviced, since deviced
waits for the answer with its bus lock held. They use only the two locks,
the mapped registers, the page through the CPU address taken at setup, the
time helpers and logging. The host's adapter sends the gracht answer. The
comment at the top of `device.c` lists this.

## QEMU and hardware

QEMU's `raspi4b` machine answers the information and clock tags with fixed
values. The board revision is the one QEMU's machine sets, and the board
model stays 0. QEMU does not implement the GPIO tags. It marks them answered
with length 0 and leaves the request bytes alone. The `gpio` field then still
holds 128 plus the line, so every GPIO request fails with `OS_EDEVFAULT` and
one error line, "firmware did not clear the gpio field (0x8N)". A NOTICE line
for the short length comes once per tag. That is expected, and the driver has
no special case for it.

Only real hardware can show:

- The board revision of the Pi 4 at hand, from the NOTICE line.
- The answer lengths the real firmware gives for the GPIO and clock tags.
  Look for "answered with N bytes" lines in the first boot log. They do not
  change the result, which the fields decide.
- Which GPIO tags come back without bit 31 in the tag code. The second board
  run showed it for set GPIO config. Look for the WARNING line
  "answered with tag code ... (bit 31 clear)", one per tag.
- Whether a set request that clears the `gpio` field without bit 31 really
  changed the line. The firmware printed `pin SDCARD_CONTROL_POWER not
  defined` at boot, so lines 4 and 6 may not switch at all.
- What the firmware answers to switching a clock off, see the NOTICE line
  "answered state ... after switching it off".
- What the firmware answers to a set clock rate request: whether the answer
  holds the asked rate, a rounded rate or the old rate, and whether a clock
  it does not have answers 0. Look for the error line "clock rate below the
  asked rate".
- That clock changes and GPIO changes finish within the 20 ms deadline.
- How long the firmware can leave the first call of a boot unanswered. The
  two slow boots only show that it was more than 20 ms, and that the answer
  was there when the cleanup job of that time looked about one second later.
  Linux
  (rpi-6.12.y) waits 3 seconds for every call.
- Whether setting a level on an input line fails, as the GPIO contract says.
  The driver sends it as Linux does and reports what the firmware answers.
- What the firmware does after it accepts the display stop tag: whether it
  stops the pixel valve and HDMI, whether it frees its framebuffer, and how
  long it takes to answer when it has a picture up. On 2026-12-20 a Pi 4
  with a screen on HDMI1 took more than 20 ms. The NOTICE line "the firmware
  answered display stop tag ... after N ms" now shows the time, up to the
  3 second deadline. Linux checks none of this. The answers themselves were
  seen on 2026-12-19: the
  Pi 4 left bit 31 of the tag code clear, and the CM5 set it with an answer
  length of 4 bytes. Both answered with buffer code success. QEMU's `raspi4b`
  machine does not implement the tag. It is expected to mark it answered with
  length 0, as it does for the GPIO tags (not checked), so on QEMU the
  request would succeed and change nothing.

## Tests

```sh
python3 testing/rpi_firmware_test.py --mutation-check
```

The runner builds the module sources against a fake mailbox and firmware with
the address and undefined behavior sanitizers. It covers the transport
(write and read order, the value written, the 32-bit width, both deadlines,
answers for another channel or address, stale and late answers), the exact
request bytes of every tag, the answer checks, short answers that succeed by
their fields, the board's GPIO answer without bit 31 (with the `gpio` field
cleared and left, for all four GPIO tags, and the note written once), clock
and information tags that still need bit 31, the QEMU-style GPIO answer, the
GPIO and clock services, the minimum rate request (kept, raised, a rate
below the asked one, an answer for another clock, an unknown clock, at most
two calls and the deadline of each), the display stop request (its exact
words, both board answers accepted with one note each, a refused tag, an
unknown buffer code, an answer after 2 seconds that is accepted with the
time in its NOTICE line, no answer before the 3 second deadline, GPIO and
clock requests that still end after 20 ms, a repeated request, and a clock
tag that still fails without bit 31 afterwards),
board tags the firmware refuses (skipped, unless it is the firmware revision),
the setup order and every setup failure, the teardown at the module stop
with each step that can fail, and two requests at once. Every call that reaches deviced asserts if it is made while a request
is handled. The runner also checks that each header compiles alone, compiles
every source for i386, AMD64 and AArch64 with `/usr/local/valicc/bin/clang`
(`VALI_CLANG` overrides it), and checks that 63 source mutations each fail an
assertion. Some of them change the shared host, which the runner copies next
to the module.
