# Broadcom SoC driver

This module is the driver for the register blocks of the Broadcom SoC of the
Raspberry Pi 4 and 5 (BCM2711, BCM2712). deviced registers each block with it
as a device of its own, the same way it does for the blocks of the RP1 chip
(`modules/platform/rp1`). Today the module serves one kind of block, the GPIO
blocks of the BCM2712. Other blocks of the SoC will be added to this module
when they move out of deviced. Before 2026-12-20 the module was named
`brcmstb-gpio`.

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

The manifest `brcm-soc.yaml` matches the compatible and asks only for
`deviceio-access`. It has no `controller-compatibles`: each block has
`gpio-controller` in its own node, so deviced uses that node.

## Files

| File | Job |
| --- | --- |
| `main.c` | Module entry points, the driver contract handlers, and the three GPIO requests from deviced, each run under the service lock. |
| `device.c`, `device.h` | GPIO-specific setup, range check, restore, and logging callbacks for the shared controller host in `modules/platform/common/controller-host.c`. |
| `gio.c`, `gio.h` | The bank layout from the firmware node, and the line requests on the registers. |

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

## Setup and teardown

Setup runs when deviced registers a block:

1. `DeviceFirmwareNodeRead` and the bank layout. A missing or bad
   `brcm,gpio-bank-widths` stops setup here, before anything is prepared.
2. `DevicePrepare`.
3. `DeviceGetResources`. The first window must be memory and cover every
   bank. Only then does `DeviceIoAcquire` map it.
4. The gpio protocol is registered with the module's IPC server (once).
5. The block starts serving requests.
6. `DeviceControllerEnable(GPIO)`. deviced may send a request before this
   returns, which is why the block already serves.

No line is read or changed during setup. A failed step logs and undoes the
steps before it.

The driver never asks for `DeviceStart`. That stage lets a device do DMA,
and a GPIO block does none. `DevicePrepare` already gives access to the
registers, and `DeviceControllerEnable` only needs a prepared device. On the
BCM2712 every peripheral has a DMA route, so deviced refuses `DeviceStart`
with `OS_ECANCELLED` (12) for a driver that never opened a DMA context. The
first Compute Module 5 run failed exactly there. Its log line, with the old
prefix of the module, was `BRCMSTB-GPIO 15: starting the device failed: 12`.

Teardown, from `OnUnregister` or `OnUnload`, runs the other way:

1. `DeviceControllerDisable(GPIO)`. `OS_EBUSY` means a device still uses a
   line, so the block keeps serving and stays registered. `OS_ENOENT` means
   deviced already ended the controller, which counts as done.
2. The block stops serving. A running request finishes first.
3. `DeviceIoRelease`, then `DeviceStop`, which undoes `DevicePrepare`.

Each step runs once. A failed step keeps the block on the list, and the next
unregistration starts at that step. There is no cleanup job as in the
firmware driver, because deviced asks again when it removes the device.

The shared host (`modules/platform/common/controller-host.c`) runs this order
and manages the device list, the protocol registration, and the two locks.
`Lock` serializes registration, teardown and unload, which call deviced.
`ServiceLock` protects the device list and the serving state. A GPIO request
holds it while it runs, so two requests never change a register at the same
time. It is never held across a call to deviced, since deviced may send a
request while it handles one of the driver's calls.

## Logging

`BRCM-SOC <device id>: serving 2 banks of GPIO lines` when a block is set
up, and an ERROR line for every failed step or refused request, naming the
line or register.

## Tests

`python3 testing/brcmstb_gpio_test.py --mutation-check`, see BUILDING.md.
