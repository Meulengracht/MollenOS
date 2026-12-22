# Broadcom SoC driver

This module is the driver for the register blocks of the Broadcom SoC of the
Raspberry Pi 4 and 5 (BCM2711, BCM2712). deviced registers each block with it
as a device of its own, the same way it does for the blocks of the RP1 chip
(`modules/platform/rp1`). The driver picks the kind of block by the
compatible list deviced sends with each device (`g_blockTypes` in
`device.c`). It serves
three kinds: the GPIO blocks of the BCM2712, the HDMI dvp blocks of the
BCM2711 and BCM2712, and the V3D power domain and reset of the pm block of
both chips. A node with any other compatible is refused. Before 2026-12-20
the module was named `brcmstb-gpio`.

## GPIO blocks

The BCM2712 of the Raspberry Pi 5 and the Compute Module 5 has two GPIO blocks
of the Broadcom set-top-box kind (`brcm,brcmstb-gpio`): `gio` at
`gpio@7d508500` and the always-on `gio_aon` at `gpio@7d517c00`. Board lines
such as `SD_PWR_ON` (the SD card power switch) and `SD_IOVDD_SEL` sit on
`gio_aon`. The driver offers the lines of each block to deviced through the
GPIO contract (`protocols/contracts/gpio.gr`). deviced then switches them for
the regulators of other devices, as it does with the firmware's GPIO expander
on a Raspberry Pi 4. Why the CM5 needs it is in
[docs/bcm2712-gpio-and-pins.md](../../../docs/bcm2712-gpio-and-pins.md).

The manifest `brcm-soc.yaml` matches the compatibles of all three kinds and
asks only for `deviceio-access`. It has no `controller-compatibles`: each
GPIO block has `gpio-controller` in its own node, the dvp node has
`#reset-cells` and `#clock-cells` itself, and the pm node has
`#power-domain-cells` and `#reset-cells` itself, so deviced uses the node of
each block.

## Files

| File | Job |
| --- | --- |
| `device.c` | The block table, the setup, range check, restore and logging hooks of each kind of block, and its tables of chip functions: GPIO for a GPIO block, reset and clock for a dvp block, power domain and reset for a pm block. Then `PLATFORM_CONTROLLER_MODULE`. The shared controller host in `modules/platform/common` supplies the module entry points, the driver contract handlers and the request handlers, which run each chip function under the block's serve lock. A request of a contract the block has no table for answers `OS_ENOTSUPPORTED`. |
| `gio.c`, `gio.h` | The bank layout of a GPIO block from the firmware node, and the line requests on its registers. |
| `dvp.c`, `dvp.h` | The reset lines and clock gates of a dvp block on its registers, and the rate of its parent clock. |
| `pm.c`, `pm.h` | The V3D power domain and reset of a pm block: the GRAFX register and, on the BCM2711, the GPU's bus bridge. |

## GPIO block registers

The layout follows Linux's `drivers/gpio/gpio-brcmstb.c`. Bank b starts at
b * 0x20 in the register window:

| Offset | Register | Use here |
| --- | --- | --- |
| 0x00 | ODEN, open-drain enable | Never written. Outputs keep the drive mode the firmware set. |
| 0x04 | DATA | Written: the level of an output. Read: the level on the line. |
| 0x08 | IODIR | 1 = input, 0 = output. |
| 0x0c to 0x1c | EC, EI, MASK, LEVEL, STAT | Interrupts. Never touched. |

`brcm,gpio-bank-widths` gives the number of lines of each bank, at most 32 and
at least 1, and at most 8 banks. The register window must hold every bank. The
device tree numbers 32 lines per bank whatever the width, so line n is bit
n % 32 of bank n / 32. On a CM5 `gio_aon` has widths `<17 6>`: lines 0 to 16
and lines 32 to 37. Any other line number is refused with `OS_EINVALPARAMS`.

Every change reads one register, changes one bit and writes it back. Nothing
is cached, because the boot firmware set up most lines and still relies on
them, for example the RP1 run line, a `gpio-hog` on `gio_aon` line 2. The
Raspberry Pi trees mark both blocks `brcm,gpio-direct` for this reason.

- Set direction to output: DATA first, then IODIR. The line shows the new
  level the moment it becomes an output.
- Set direction to input: IODIR only. The contract ignores the value.
- Set value: refused with `OS_EPERMISSIONS` for an input, as the contract
  asks. deviced always sets the direction of a line before its level.
- Get value: the DATA bit, for an input or an output.

Reading DATA gives the line levels. An output pulled to the other level from
outside would be written back at that level by a change to another line of
its bank. Linux's driver with `brcm,gpio-direct` has the same limit.

## HDMI dvp block

The HDMI nodes of the BCM2711 and BCM2712 name the dvp block
(`brcm,brcm2711-dvp`) for their reset line and their audio clock. The driver
offers its six reset lines through the reset contract
(`protocols/contracts/reset.gr`) and its two clock gates through the clock
contract (`protocols/contracts/clock.gr`). Until 2026-12-20 deviced switched
them itself (`services/deviced/bus/platform/owners/dvp.c`).

The layout follows Linux's `drivers/clk/bcm/clk-bcm2711-dvp.c`:

| Offset | Register | Use here |
| --- | --- | --- |
| 0x04 | SW_INIT | Bit n holds reset line n, for lines 0 to 5. A set bit holds the device on that line in reset. |
| 0x08 | MISC_CONFIG | Bit 3 gates clock 0 and bit 4 gates clock 1. A set bit stops the clock. |

The tree gives the block 0x10 bytes, and the driver needs 0x0c of them.

| Request | What the driver does |
| --- | --- |
| `assert(line)` | Sets the bit of the line. |
| `deassert(line)` | Clears the bit of the line. |
| `set_enabled(clock, true)` | Clears the gate bit, so the clock runs. `false` sets it. |
| `get_enabled(clock)` | Reads the gate bit. A clear bit means the clock runs. |
| `get_rate(clock)` | Answers the rate of the parent clock. Reads no register. |
| `set_min_rate(clock, rate)` | The rate cannot change. A minimum at or below the parent rate answers `OS_EOK` with the parent rate, as `clock.gr` asks for a clock that is fast enough. A higher minimum answers `OS_ENOTSUPPORTED` and logs a warning. A minimum of 0 is refused with `OS_EINVALPARAMS`. |

A line above 5 or a clock above 1 is refused with `OS_EINVALPARAMS`, as the
`rp1` module refuses a clock it does not serve. Every switch is one read of
its register and one write of it back with only its own bit changed. Nothing
waits before or after the write, as in Linux.

deviced counts the users of each line and clock (`reset-owner.c` and
`clock-owner.c` in `services/deviced/dependency/controller`) and sends a
request only for the first and the last user. The driver does what each
request says and keeps no count. A clock gate that the first user finds
running is left running after the last user, as for every clock that the
clock owner serves.

Parent clock: both clocks run at the rate of the block's parent, clock 0 of
the dvp node's own `clocks` property. On the bundled trees that is
`clk_108MHz`, a fixed clock of 108 MHz. The driver reads the rate once
during setup with `DeviceClockGetRate(device, 0)`, after `DevicePrepare`.
deviced answers a fixed clock from the tree. When no rate can be read, or
the rate is 0, the block serves its reset lines only: the driver enables
`DEVICE_CONTROLLER_RESET` alone and logs why. A device that names one of its
clocks then keeps waiting.

No register access before the first request: setup maps the range and reads
nothing, and so does teardown. The first access is made by the first reset or
clock request from deviced. On QEMU's `raspi4b` machine nothing answers at
the address of the block, and a read there ends in an external abort, which
ends this driver. On the Pi 5 the dvp node is enabled in the stock tree, so
the block is set up on every Pi 5 boot even while no device uses it.

## pm block

The V3D GPU node of the Raspberry Pi 4 and 5 names `power-domains = <&pm 1>`
and `resets = <&pm 0>`. The driver offers that domain through the power
domain contract (`protocols/contracts/power_domain.gr`) and that reset
through the reset contract. Until 2026-12-20 deviced switched them itself
(`services/deviced/bus/platform/owners/pm.c`). The register rules are the
same as before and follow Linux's `drivers/pmdomain/bcm/bcm2835-power.c`.
`pm.c` describes them in full at its top.

| Chip | Compatible | Ranges used | GRAFX register |
| --- | --- | --- | --- |
| BCM2711 | `brcm,bcm2711-pm` | "pm" and "rpivid_asb", found by name in `reg-names`. "asb" is never mapped. | 0x10c |
| BCM2712 | `brcm,bcm2712-pm` | "pm" | 0x304 |

| Request | What the driver does |
| --- | --- |
| `deassert(0)` | Powers the GPU on: sets bit 6 of GRAFX, then on the BCM2711 starts the master side and then the slave side of the bus bridge, waiting for each to answer. |
| `assert(0)` | Powers the GPU off: the same steps in reverse. |
| `set_enabled(1, any)` | Answers `OS_EOK` and changes nothing. The only switch of this domain is the reset bit. |
| Any other domain or reset | Refused with `OS_EINVALPARAMS` and an ERROR line. |

- Every write carries the password 0x5a000000 in its top byte, and keeps the
  other bits of the register as they were.
- On the BCM2711 the bridge must read its identity, 0x62726467, before
  anything is written. QEMU's `raspi4b` machine reads zero there, so the
  power on fails with `OS_EDEVFAULT` and one log line.
- The identity register sits at 0x20 of "rpivid_asb", which the tree gives
  only 0x20 bytes. deviced publishes the range with 0x24 bytes (board rule
  in `services/deviced/firmware/boards/bcm.c`, see
  [device controllers](../../../docs/device-controllers.md)). A shorter range
  is refused at setup.
- A bridge side that does not answer within 1000 reads fails the step with
  `OS_ETIMEOUT`. Every step done is undone in reverse, the failed one
  included. A failed power on leaves the GPU off, and a failed power off
  leaves it on.
- When an undo step fails as well, the remaining undo steps still run and
  the GPU is marked faulted. A faulted GPU is not powered on again until a
  power off completes in full.
- No register access before the first request. Setup and teardown map and
  unmap the ranges only.
- The kernel writes the watchdog registers of the same block (0x1c to 0x24,
  `kernel/arch/aarch64/boards/rpi/power.c`) for a reboot and a power off.
  The driver never touches them.
- Reset 0 is counted now. deviced's reset owner sends `deassert` for its
  first user and `assert` for its last. deviced's own pm owner let one
  device at a time hold it and gave a second `OS_EBUSY`. No bundled tree has
  a second device that names it.
- The power domain is acquired before the GPU's clock (firmware clock 5),
  and reset 0 after it. So the clock runs while the reset bit and the bridge
  change. That is the order of deviced's dependency plan.

The pm node of the BCM2711 also names four clocks, the clocks of its power
domains. deviced leaves them out of the node's plan (the second board rule
in `boards/bcm.c`), so the node is handed to this driver without them.

## Setup and teardown

Setup runs when deviced registers a block:

1. The kind of block from the compatible list of the description deviced
   sends (the block table `g_blockTypes` in `device.c`, searched by the
   shared host), then `DeviceFirmwareNodeRead` for a GPIO or pm block. A
   compatible the driver does not know stops setup here. For a GPIO block,
   a missing or bad `brcm,gpio-bank-widths` stops setup here too, before
   anything is prepared.
2. `DevicePrepare`.
3. `DeviceGetResources`. The first window must be memory and cover every
   bank of a GPIO block, or the 0x0c bytes of a dvp block. A pm block needs
   a "pm" window that reaches past its GRAFX register, and on the BCM2711 a
   "rpivid_asb" window of 0x24 bytes. Only then does `DeviceIoAcquire` map
   them.
4. For a dvp block, the rate of the parent clock (see above).
5. The contracts of the block are registered with the module's IPC server
   (once each): gpio for a GPIO block, reset and clock for a dvp block,
   power domain and reset for a pm block.
6. The block starts serving requests.
7. `DeviceControllerEnable` with the kinds of the block: GPIO, reset and
   clock (reset alone without a parent rate), or power domain and reset. deviced may send a request
   before this returns, which is why the block already serves.

No register is read or changed during setup. A failed step logs and undoes
the steps before it.

The driver never asks for `DeviceStart`. That stage lets a device do DMA,
and no kind of block does any. `DevicePrepare` already gives access to the
registers, and `DeviceControllerEnable` only needs a prepared device. On the
BCM2712 every peripheral has a DMA route, so deviced refuses `DeviceStart`
with `OS_ECANCELLED` (12) for a driver that never opened a DMA context. The
first Compute Module 5 run failed exactly there. Its log line, with the old
prefix of the module, was `BRCMSTB-GPIO 15: starting the device failed: 12`.

Teardown runs when the module stops (`OnUnload`, from the driver contract's
`stop` or from `exit`), and after a failed setup. It runs the other way:

1. `DeviceControllerDisable` with the kinds it enabled. `OS_EBUSY` means a
   device still uses a line or a clock, so the block keeps serving and
   stays listed. `OS_ENOENT` means deviced already ended the controller,
   which counts as done.
2. The block stops serving. A running request finishes first.
3. `DeviceIoRelease`, then `DeviceStop`, which undoes `DevicePrepare`.

Each step runs once. A failed step is logged and ends the teardown of that
block, which keeps what was not released, and the next block is torn down.
Nothing tries again, except that the module stop makes one more attempt for
a block whose setup failed and whose teardown did not finish. The driver
contract has no call that removes a single device.

The shared host (`modules/platform/common/controller-host.c`) runs this order
and manages the device list, the protocol registration, and the locks.
`Lock` serializes registration and the module stop, which call deviced.
`ListLock` protects the device list and is held only to find a device. Each
block has its own `ServeLock`, which a request of that block holds while it
runs, so two requests never change a register of one block at the same
time, while a request to another block goes on. No two blocks share a
register or any driver state. No lock is held across a call to deviced,
since deviced may send a request while it handles one of the driver's
calls.

## Logging

`BRCM-SOC <device id>: serving 2 banks of GPIO lines` when a GPIO block is
set up. `BRCM-SOC <device id>: serving the dvp block (6 reset lines, 2 clock
gates at 108000000 Hz)` when a dvp block is set up, or `(6 reset lines, no
clock gates)` after a warning that says why. `BRCM-SOC <device id>: serving
the pm block of the BCM2711 (V3D power domain 1 and reset 0)` when a pm block
is set up. An ERROR line for every failed
step or refused request, naming the line, clock or register.

## Tests

`python3 testing/brcm_soc_dvp_test.py --mutation-check` (the dvp block, the
block table and the GPIO block next to it) and
`python3 testing/brcm_soc_pm_test.py --mutation-check` (the pm blocks), see
BUILDING.md.
