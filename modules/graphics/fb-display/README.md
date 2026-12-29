# fb-display

fb-display serves the display contract (`protocols/contracts/display.gr`) on the
framebuffer that the firmware set up before the system started. It is for machines
without a display driver, such as a PC or QEMU. It has no hardware to drive. There is one
output that is always connected, with the one mode the firmware chose.

The module is the backend of [display-common](../display-common/README.md), like
`bcm-display`. The design is in sections 4.12 and 7 of
[the Vioarr design](../../../docs/vioarr-design.md). Stage S3 builds it.

## Files

| File | What it holds |
| --- | --- |
| `device.h` | The state of the module and the functions its files share. |
| `framebuffer.c` | The check of the firmware's mode, and the copy of pixels. |
| `storage.c` | The images, which are ordinary SHM memory, and their tokens. |
| `service.c` | The backend calls and the step of the worker. |
| `session_handle.c` | The link to the handle service in `modules/graphics/session-handle`. |
| `main.c` | The entry points, the start and the unload, the worker job and the calls to syslogd. |

## The mode

`FbDisplayFramebufferCheck` takes a framebuffer with 32 bits for each pixel and 8 bits for
each color. Green must be in bits 8 to 15. Red and blue can be on either side of it. With
red at the low end the copy exchanges the two colors of every pixel.

The kernel reports a mask for each color. UEFI gives 0xFF. The BIOS loader stores the
number of bits there, so the module takes 8 as well. Every other mode is refused with a
line in the log: no framebuffer, the text mode of a PC, 16 bits, colors of another size,
a picture larger than `FB_DISPLAY_MAX_IMAGE_BYTES`, and rows so long that all of them take
more than twice that (`FB_DISPLAY_MAX_FRAMEBUFFER_BYTES`). syslogd then keeps the screen.

No firmware tells the refresh rate, so the module says 60 Hz.

## When an image is on the screen

An image is memory of the module that the client maps too. The monitor never reads it. The
worker copies it to the framebuffer.

- `Apply` and `Present` keep the list and wake the worker. A second list is refused with
  `OS_EBUSY` until the first one is on the screen.
- The worker shows a list at the next frame of a clock with 60 frames each second, counted
  from the start of the module. It copies the whole image, reads the clock, and then
  reports the list as taken. The time in `presented` is the time after the copy.
- A list without an image writes black. The firmware's output cannot be turned off.
- When no list waits, the worker sleeps without a timer.

The monitor reads the framebuffer at its own time, so a picture can tear.

## The rows of the console image

syslogd draws into its console image while it is on the screen. The module shows a copy,
so it has the call `UpdateRows` and the bit `DISPLAY_FEATURE_UPDATE_ROWS`. syslogd then
names the rows it drew (`update_rows` in the contract).

The request only notes the rows and wakes the worker, which copies them at once. It does
not wait for a frame. There are two reasons to leave the copy to the worker. All copies are
then made in one place with the module lock held, so no image can be freed under one of
them. And a burst of drawing costs one copy: rows that are named before the worker runs
become one range. Rows that are still waiting when another picture comes are dropped,
because they belong to the picture before it.

The module logs nothing for a list or a copy. A line would be drawn by syslogd, and that is
the next copy.

## Start and stop

deviced registers the boot framebuffer as a device with the vendor `0xFFEF` and the product
`0x40`, as its last startup step (`services/deviced/bus/legacy/framebuffer.c`). `main.c`
then does this:

1. Check the mode and map the framebuffer.
2. Start the handle service of the sessions.
3. Create the display service and attach the contract.
4. Ask syslogd to stop drawing on the framebuffer (`sys_log.inhibit`).
5. Announce the display protocol.

syslogd is asked as late as possible, as the log is off the screen from then on until
syslogd has its console image. When step 4 or 5 fails, the module calls `uninhibit`, and
the log is drawn on the framebuffer as before. It does so too when the answer to `inhibit`
got lost. The unload does the same at its end. It has no effect once syslogd has had a
console image, as syslogd never goes back to the framebuffer then.

`OnDeviceRemove` answers `OS_ENOTSUPPORTED`. The framebuffer cannot be unmapped, and nobody
removes it.

## Images without this module

`modules/graphics/CMakeLists.txt` adds the module for every platform but the Raspberry Pi.
There `bcm-display` tells the firmware to stop, and the firmware may use the framebuffer's
memory for something else after that. An image must never hold both modules.

## Tests

`testing/graphics/fb-display/fb_display_test.py --mutation-check`. BUILDING.md describes it
under "Display on the firmware's framebuffer", and the QEMU runs that check the picture on
the screen (`testing/virtio_boot.py --screendump`). They have run with q35, `pc` and
`virt` with `ramfb`. No real PC has run the module yet.
