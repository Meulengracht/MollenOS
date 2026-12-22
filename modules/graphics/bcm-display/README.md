# bcm-display

`bcm-display` drives HDMI0 on the Raspberry Pi 4 (BCM2711) and Raspberry Pi 5 / CM5 (BCM2712). It serves `protocols/contracts/display.gr` through `modules/graphics/display-common`. Stage 4 handles one fixed mode (1920x1080 at 60 Hz, CEA VIC 16) with linear `XRGB8888` and `ARGB8888` images.

## Directory layout

- `hardware/include/bcm_display/` holds the pure-C register, mode, and backend interfaces shared with host tests.
- `hardware/common/` builds the 1920x1080 timing table, clock floor helpers, and CEA-861 AVI InfoFrame bytes.
- `hardware/bcm2711/` drives HVS generation 5, Pixel Valve 2, and the HDMI0 VC5 encoder and PHY.
- `hardware/bcm2712/` drives HVS generation 6 (C0 and D0 steppings), Pixel Valve 0, and the HDMI0 VC6 encoder and PHY.
- `module/` binds the driver to Vali through `ctt_driver`, `deviced`, `display-common`, and `libddk`. `module/render.c` asks the graphics service for the progress records of the images the GPU renders into. `module/render_wait.c` waits on the record of a held present, with the futex calls of `module/record_futex.c`. `module/session_handle.c` connects display-common to the handle service in `modules/graphics/session-handle`, which makes the session handles and reports the closed ones.

Every register access, clock rate call, reset, and delay in `hardware/` goes through callbacks in `struct BcmDisplayHwConfig`. Nothing under `hardware/` touches Vali runtime APIs directly.

## Devices and register windows

The manifest binds three nodes per SoC:

- BCM2711: `brcm,bcm2711-hvs`, `brcm,bcm2711-pixelvalve2`, `brcm,bcm2711-hdmi0`
- BCM2712: `brcm,bcm2712-hvs`, `brcm,bcm2712-pixelvalve0`, `brcm,bcm2712-hdmi0`

Bring-up waits until all three arrive. It maps and probes only the scaler first, so an absent scaler (such as QEMU `raspi4b`) exits before touching the pixel valve, HDMI0, or `syslogd`. For HDMI0, `platform.c` maps indices 0, 1, 2, 3, 4, 6, and 8 (`hdmi`, `dvp`, `phy`, `rm`, `packet`, `csc`, `hd`). Indices 5, 7, and 9 stay unmapped because index 9 on Pi 4 is the kernel `intr2` L2 interrupt controller. Only HDMI0 is bound so the shared `hd` window is never registered twice.

## Start and stop order

`platform.c` runs the start in the order of `enum BcmDisplayStartStep` in `device.h`:

1. `DevicePrepare` on the three nodes, their resources, the scaler window and the scaler probe.
2. The pixel valve and HDMI0 windows, `DMAOpen`, the choice of scanout memory, `DeviceStart` on the scaler node, and the reservation of the pixel valve interrupt line (handler and resources installed, delivery still off).
3. `sys_log.inhibit`. A failed inhibit ends the bring-up, and the firmware keeps the display.
4. `DeviceDisplayStopFirmware`. A failed request only logs a warning, as Linux does. From here on `syslogd` stays inhibited for the rest of the boot, also when the module stops.
5. Delivery of the frame interrupt, `DisableBootPipeline` and `InitScaler`.

Steps 1 and 2 can fail but write no display register, so they all run before the inhibit and the firmware stop. A failure after step 4 logs one ERROR line saying that the display was taken from the firmware, the bring-up failed, and the screen stays dark.

`BcmDisplayPlatformStop` undoes the steps in reverse order and stops at the first one that fails, so a later call goes on from there. The interrupt line is freed and the DMA context closed before any `DeviceStop`, as deviced refuses a stop while either is held. Each node gets `DeviceStop` once.

## Scanout memory

`storage.c` checks `DMAContextGetFlags` after opening the HVS DMA context:

- On Pi 5 (`iommu4`), `DMA_CONTEXT_TRANSLATED` is set. Images come from `DMACreateStorage` and `DMAMapSHMPersistent` with a single contiguous IOVA segment and `DMAToDevice` direction. Active display list slots track `DMABeginUse` and `DMAEndUse` in fixed-address `SlotUses[2]` tokens.
- On Pi 4 (direct DMA), `DMA_CONTEXT_TRANSLATED` is clear. Images come from `DMAAllocate` with `Contiguous = true` inside the 48 MiB device pool.

Both paths export reusable read/write SHM grant tokens restricted to the caller's security group (`GrantTokenTargetTypeSpecific`).

`share_image` gives an image a second read/write token for its whole storage, which any process can attach (`GrantTokenTargetTypeAny`), so the graphics service can import it and the V3D can render into the image (stage 1 of `docs/display-render-wait-design.md`). `Any` is the receiver for bring-up only (Q14 of `docs/display-driver-design.md`): the module cannot learn the graphics service's security group yet. `BcmDisplayStorageShare` makes the token from the storage of either path (the SHM handle on Pi 5, `DMABufferStorageId` of the device pool buffer on Pi 4) and refuses an image whose release has started. `BcmDisplayStorageUnshare` revokes it. display-common keeps the token and revokes it before it asks for the storage to be freed.

## Render sources and held presents

The module can wait for the GPU jobs that render an image before it shows the image (stage 4 of `docs/display-render-wait-design.md`, mechanism R4). It gives display-common the render source calls of `module/render.c`, so its devices report bit 0 of `DisplayDeviceInfo.Features` and serve `attach_render_source` and `present_rendered` (version 2 of `display.gr`). A render source is the progress record of the graphics session that imported the image's shared token: one page that only the graphics service writes, with the request ID of the newest job the session accepted and the request ID up to which every job has ended (`ddk/graphics/progress-record.h`).

`Attach` only queues the request and wakes the setup job. It never calls deviced or the graphics service, because it runs in a request of the display contract and must not wait. The setup job (`BcmDisplayRenderSetupJob`, a usched job started by `OnLoad`) takes one queued request at a time:

1. Before its first search it asks deviced for its device events (`sys_device_subscribe`), once for the life of the module. deviced sends an event only to a client that asked, so without this request the answer to the next question never arrives. A request that cannot be sent fails the source, and the next source sends it again. Then it asks deviced for the drivers of the graphics protocol (`get_devices_by_protocol`) and waits up to 2 seconds for the `protocol_device` event that names the image's graphics device. deviced sends one event for each device and none that says it is done, so a device that is not there costs the whole wait.
2. It opens the module's graphics session with that driver (`open`, version 2, feature bit 4 required). The graphics service gives each caller one session and answers a repeated open with the same session, so every image of one graphics device shares it. The reply carries the token of the session handle. The module imports it for a new session and keeps the handle until the session is closed, so the graphics service ends the session when the module is gone. A repeated open returns the token that is used up already, so the module compares the session first. A handle that cannot be imported closes the session again and fails the attach. After a restart of the service the open gets a new session: the module closes the old handle and imports the new token.
3. It asks for the record with the image's shared token (`open_progress`).
4. It attaches the record token and maps the record read-only. The record must have layout version 1 (`GRAPHICS_PROGRESS_RECORD_VERSION`) and the session generation `open_progress` named.
5. It takes the module lock and reports the result with `DisplayServiceRenderSourceDone`. display-common sends `render_source_ready` to the client.

Each call to deviced or the graphics service waits at most 1 second for its answer (`gracht_client_await_timeout` with `GRACHT_AWAIT_ASYNC`). The answers arrive on the job of the module runtime that reads the module's I/O set (`librt/libcrt/module.c`), so requests of the display contract are served while the setup job waits. A request whose answer did not come is forgotten by the client (`RequestAbandon`), so a late answer is dropped. The setup job holds neither the module lock nor its own lock while it waits. The handler of the `protocol_device` event takes only the setup job's own lock, because the job that reads the I/O set must never wait for the module lock.

Every failure of the setup is logged with the image, its session and the graphics device, for example `bcm-display: image 1 of session 1, graphics device 7: graphics driver 12 gave no progress record for the image (export 404): 2`, and is reported as a failed attach. Nothing stays attached after a failure. A success logs `bcm-display: image <n> of session <n> follows the progress record of graphics device <id> (session generation <n>)`. When the image is released while the setup runs, display-common answers the report with `OS_ENOENT` and ends the source at once.

`Read` loads the change count first with acquire order, then the state, `AcceptedThrough` and `EndedThrough`. A record whose layout version is no longer 1 is broken: `Read` logs it and reports a session generation of zero, which no attach reported, so display-common ends the source and shows its held presents (the generation rule of the render wait design). `Destroy` releases the record attachment, which also removes the mapping. The graphics session stays open for the life of the module. The unload stops the setup job, which reports every request still queued as cancelled, and then closes each graphics session and, after it, its session handle (`BcmDisplayRenderCloseSessions`).

When `present_rendered` holds a present, display-common calls `PresentHeld`, and the module wakes its worker. Each run of the worker calls `DisplayServiceRenderProgress` with the monotonic time after it reported the list the scaler took, and display-common gives the held present to the scaler once its jobs ended, or after its 2 second deadline.

### The render wait job

Between two runs, the worker no longer polls a held present (stage 5, R8). The render wait job (`module/render_wait.c`, a usched job started by `OnLoad`) waits for the present's record instead:

1. At the end of each step (`BcmDisplayServiceStep`) the worker calls `BcmDisplayRenderWaitStepped`. When a present is held, the idle job starts to look.
2. The job takes the module lock and reads, from `DisplayServiceRenderWaiting`, the source of the held present with the earliest deadline, the `Changes` value of display-common's last reading and that deadline. A deadline of zero means that the worker has not seen the present yet: the job wakes the worker at once and waits for its step.
3. It drops the module lock and waits on the record's `Changes` word with that value and that deadline (`BcmDisplayRecordWait` in `module/record_futex.c`): a shared futex wait, without `FUTEX_FLAG_PRIVATE`, with the async context of the job, so the module's one execution unit keeps serving requests. The kernel compares the word with the value before it queues the wait, so a change between display-common's reading and the wait ends the wait at once, and no wake is lost.
4. The graphics service wakes the word after each change that ends a job or changes the session's state. When the wait ends, the job takes the module lock again, goes back to idle and wakes the worker. The worker's step then gives the present, or the job waits again.

While the job works, `BcmDisplayServiceNeedsPoll` keeps the 16 ms timer (`BCM_DISPLAY_POLL_PERIOD_NS`) only for a list the scaler has not taken. If a futex call fails with anything but a wake, a changed value (`OS_EINTERRUPTED`) or the deadline (`OS_ETIMEOUT`), the job logs one line, for example `bcm-display: render wait for image 2 of session 1, graphics device 64: waiting on the progress record failed: 6, the worker polls held presents every 16 ms from now on`, wakes the worker and waits for nothing more. The worker then polls held presents every 16 ms, as before stage 5, so no image is shown later than with the poll.

The first wait that the graphics service ended with a wake logs one line for the life of the module: `bcm-display: render wait for image <n> of session <n>, graphics device <id>: a wake of the progress record ended the wait, held presents follow the record from now on`. A board log with this line shows that the futex path ran.

The job never waits on a record that is gone, and never holds a lock while it waits:

- It keeps nothing of the source past the unlock except the record's address, the value and the deadline. After the wait it finds the present again through display-common.
- Before a mapped record is released (`__ReleaseRecord` in `module/render.c`, which `Destroy` uses), `BcmDisplayRenderWaitForget` wakes the word while the record is still mapped, when the job waits on that record, and clears the job's source. The job then looks again without waking the worker.
- When the worker's step gave the present the job waits for, or found another one with an earlier deadline, `BcmDisplayRenderWaitStepped` wakes the word, and the job looks again.
- The unload calls `BcmDisplayRenderWaitStop` after the worker has ended: it sets the job's state to stopping, wakes the word the job waits on and the job's condition, and joins the job. Then the setup job ends and the display service stops.

The module has one execution unit, and a job runs until it waits, so no release of a record runs between the unlock and the moment the kernel queued the wait. The one exception is a wait that the kernel queues from a forked thread, when the job's async queue has no room for a wait record (`FutexWait` in `kernel/sync/futex.c`). A wake of the module in that window finds no waiter. The wait then ends at the present's deadline, or with an error when the record was released and its mapping is gone. When the record was released the job only looks again, whatever the wait returned, and the futex path stays on. A wake of the module that answers `OS_ENOENT` (no waiter queued) is fine. One that fails otherwise is logged and ends the futex wait as above, and the job then returns at the present's deadline, at most 2 seconds later. A failure while the unload stops the job is logged and leaves the job stopping, so the join ends.

## Session handles

The module is a handle service of the kernel (`os/handle.h`), as `filed` is for open files (E1 of `docs/display-session-end-design.md`). Each display session is tied to one resource of the module's registration, and its client holds the only reference to it. When the client closes it, or its process ends and the kernel closes every handle of the process, the kernel queues the resource's ID, and the module ends that session in display-common. Another client can then take control.

The handle service itself is `modules/graphics/session-handle`, which the V3D module uses as well. The module's own part (`module/session_handle.c`) is the pair of calls it gives display-common, its lock, and the call that ends a session.

- `BcmDisplaySessionHandlesStart` runs in `__StartIfReady` before the display service starts, as the first `open` needs the registration. It calls `SessionHandleServiceStart`: `OSNotificationQueueCreate`, `OSHandleRegisterProvider` with that queue, then the cleanup job. A failure is logged, undoes the earlier steps in reverse order, and the bring-up stops. When the display service fails to start after it, the job is told to stop and the unload joins it.
- `Create` (the session handle call display-common gets, `SessionHandleCreate`) refuses a principal that a token cannot name (zero or above `UINT32_MAX`), makes a resource with `OSHandleCreate` and an access mask of zero, makes a single-use token of it for the caller's group (`GrantTokenResourceTypeProvider`, `GrantTokenTargetTypeSpecific`, `GrantTokenFlagsSingleUse`), and then closes the module's own reference with `OSHandleRelease`. The token needs that reference, so it comes first. From then on the token holds the resource until the client imports it. A failed token closes the reference again, and a failed close revokes the token, so no failed `open` leaves a handle a client could import. `Revoke` calls `OSGrantTokenRevoke`. After the stop `Create` answers `OS_EBUSY`.
- The cleanup job waits on the queue without a lock, with the job's asynchronous context, so the module's other jobs keep running. A wakeup only says that IDs may wait: the job reads them with `OSHandleReadCleanup` in batches of `SESSION_HANDLE_CLEANUP_BATCH` (16) until a read gives none, and an old wakeup gives one empty read. For each batch it takes `g_lock` and calls `DisplayServiceSessionHandleClosed` for each ID. `OS_ENOENT` (no session has the ID) is the normal answer for a client that closed its session first, and is not logged. `OS_EBUSY` means the scaler has not taken the client's last list yet, so the list that turns the output off must wait: the session stays closing and keeps control, the module logs one notice line that says so, and `DisplayServiceCollect` of a later worker step ends the session. Any other error is logged as an error, and `DisplayServiceCollect` tries the session again. A failed read is logged and ends the round: the kernel keeps the IDs and posts the queue again. A failed wait is logged, and the job sleeps 16 ms before it waits again. Neither ends the job.
- `SessionHandleServiceClose` does nothing unless the state is stopping, so it never destroys the registration or the queue while the job runs.
- The unload, after the setup job ended: `SessionHandleServiceStop` under `g_lock` moves the state to stopping and posts the registration on the queue with `OSNotificationQueuePost`, which reaches the queue as the kernel's own cleanup post does. The job wakes, sees the stop and ends without reading. The unload joins it, then `SessionHandleServiceClose` destroys the registration and then the queue, and only then does the display service stop. The job reads the registration and calls display-common, so it ends before both go. IDs that come after the stop are not read: the closed registration frees them, and the stop of the display service ends every session and revokes its token.

## Hardware notes

- BCM2712 stepping C0 (`0x53`) and D0 (`0x54`) have different register offsets and alpha-mode bits. `hvs6.c` reads `HVS6_VERSION` first and selects the matching offset table and CSC table.
- Clearing `HDMI6_HD_VID_CTL_ENABLE` on BCM2712 hangs the system. `hdmi6.c` sets `CLRRGB` and `BLANKPIX` when disabling video and leaves the enable bit alone.
- `BcmDisplayPvFastInterrupt` clears `VFP_START` (bit 7 at offset `0x28`), increments an atomic counter, and signals the module event. It uses no globals, no strings, and no library calls.
- A failed `EnableOutput` stops the scaler channel, the pixel valve and the HDMI PHY again before it returns, so the scaler no longer reads the image. Every stop step runs even when an earlier one fails. When that stop fails too, the output stays in state `Starting` and `DisableOutput` tries again.
- The waits for the HDMI active bit and for the FIFO recenter done bit only log a warning on a timeout and go on, as Linux does (`vc4_hdmi_encoder_post_crtc_enable`, `vc4_hdmi_recenter_fifo`).
- The video start writes `HD_VID_CTL` twice. The first write sets the video enable bit together with `CLRRGB` and the frame counter reset. The second write only clears `BLANKPIX`, and the word is read again before it, as Linux does. On BCM2711 `CLRRGB` and the frame counter reset act once when written and read back as 0. A second `CLRRGB` with the video enable bit set stops the HDMI block from taking pixels: the scaler channel fills its output buffer, no frame interrupt comes and the display list is never taken. This was the cause of the Pi 4 stall of 2026-12-19 and 2026-12-20.
- The AVI InfoFrame write waits for its packet slot twice, up to 100 ms each time, as Linux does (`vc4_hdmi_stop_packet`, `vc4_hdmi_write_infoframe`). Before the packet memory is written the slot must be idle, which the packet status word shows. When it stays busy the InfoFrame is left out, one line is logged and the start goes on. After the slot is switched on the status word must show the packet. When it does not, one line is logged and the start goes on.
- Every failed step logs one line that names the SoC, the block and the step, for example `bcm2711: HDMI0 PHY setup failed (9)`. Each clock request logs the rate the firmware set.
- The BCM2711 start never touches the HDMI0 reset line of the dvp block. Linux (`vc5_hdmi_reset`) asks for that reset on both SoCs, but the dvp block driver gives no reset time, so the request does nothing and Linux pulses the line on neither board. The BCM2712 start still pulses it through `ResetHdmi` (`DeviceReset`), because that path showed a picture on the CM5, and keeps it until a board run without the pulse is recorded.
- The worker counts the frame interrupts since the last output start. The first one after a start logs `bcm-display: first frame interrupt N ms after the output start`, which shows that the pixel valve runs.
- When the scaler has not taken a display list 200 ms after the worker first saw it, the worker logs a report (`DumpState`). Every line starts with `bcm-display: list <word> (sequence <n>)`:
  1. `not taken after N ms`: the active list word and the scaler channel, pixel valve and HDMI registers both SoCs have.
  2. `sample 1`: the frame interrupt count since the output start and the registers that move while frames run (scaler line and frame counters, `PV_STAT`).
  3. `scaler and pixel valve`: on BCM2711 the global scaler words, `DISPEOLN` with the channel that feeds PV2, and the background word. On BCM2712 the scaler control word. Then the pixel valve interrupt enable and status words.
  4. `HDMI`: `HD_VID_CTL`, the DVP clock stop word, the PHY reset and power words, `RM_CONTROL`, and on BCM2711 the hot plug word. BCM2712 reads hot plug only through a GPIO, so it is left out.

  At least 16 ms later, on a later worker run, one `sample 2 (N ms later)` line repeats the count and the moving registers. If they did not change, the scaler or the pixel valve stands still. The backend writes lines 2 to 4 as text and leaves out what its SoC lacks, so no line shows a value that was not read. The pending list stays as it is.

## Tests

Run the host test suite with ASan, UBSan, AArch64 cross-compile, and 214 mutations. It also builds `module/platform.c`, `service.c`, `interrupt.c`, `render.c`, `render_wait.c`, `record_futex.c` and `session_handle.c` against the stand-ins in `testing/graphics/bcm-display/module_host.c`, once with `module_test.c`, once with `render_test.c`, which drives the setup job through its success and every failure, the worker report and the render wait job, and once with `session_handle_test.c`, which drives the start, `Create`, `Revoke`, the cleanup job and the stop of the session handles. The stand-ins of the handle service calls answer as `kernel/handles/provider.c` and `grants.c` do: a token can only be made from a reference the module still holds, a closed registration frees its queued IDs, and a read that leaves IDs behind posts the queue again. The stand-in of the futex answers as the kernel does: a wait whose word no longer holds the value returns `OS_EINTERRUPTED` at once, and a wake without a queued waiter returns `OS_ENOENT`:

```sh
python3 testing/graphics/bcm-display/bcm_display_test.py --mutation-check
```

The ctest `graphics-progress-record` of `testing/graphics` builds `module/record_futex.c` too. A second process waits on its read-only mapping of a progress record over Linux futexes, while the first runs the graphics service, and `testing/graphics/progress_mutations.py` checks that a wait which loads `Changes` again, instead of using the value it read, is caught.

For board verification, build a test image with `testing/target/displaytest`:

```sh
python3 testing/sdtransfer_image.py --program displaytest \
    --build build/rpi4 --output build/rpi4-displaytest.img
```

With `--arguments gpu-present` the second image is shared with the graphics service and the V3D renders into it before it is shown. With `--arguments gpu-render-wait` the module itself waits for those jobs. With `--arguments session-end` a child process of the program takes the control session and ends without `close`, and the program must then get control. `testing/target/displaytest/README.md` lists the result lines of every mode.
