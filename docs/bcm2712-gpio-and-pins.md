# BCM2712 GPIO lines and eMMC pin states

On a Compute Module 5 deviced held the eMMC host back from its driver. The
board log said:

```text
Platform: mmc@fff000 waits for supply sd-vcc-reg before its driver can start (3 of 5 dependencies have no owner)
```

This note describes the two pieces that give those dependencies owners: a
driver for the Broadcom STB GPIO blocks, and a pin state owner in deviced for
the BCM2712 pin controllers. It builds on
[device controllers](device-controllers.md) and
[device supplies](device-supplies.md), which explain owners, controllers and
regulators.

## What the eMMC host needs

The host is `mmc@fff000` (`brcm,bcm2712-sdhci`) in `bcm2712-rpi-cm5-cm5io.dtb`.
Its plan has five entries, in plan order:

| Entry | Node | Owner |
| --- | --- | --- |
| `vqmmc-supply` | `sd-io-1v8-reg`, regulator-fixed, always on, no line | The regulator owner. It needs no GPIO controller. |
| `vmmc-supply` | `sd-vcc-reg`, regulator-fixed, `gpios = <&gio_aon 4 0>`, boot-on | The regulator owner, once line 4 of `gio_aon` has a GPIO controller. |
| `clocks` | `clk-emmc2`, fixed-clock | None needed. The plan marks it fixed. |
| `pinctrl-0` | `emmc_cmddat_pulls` on `pinctrl@7d504100` | The pin state owner (new). |
| `pinctrl-0` | `emmc_ds_pull` on `pinctrl@7d504100` | The pin state owner (new). |

Before this change three entries had no owner: the card regulator, because
nothing served `gio_aon`, and both pin states, because nothing owned a BCM2712
pin controller.

## How the Raspberry Pi 4 does it

The Pi 4 SD host (`emmc2`) names the same two regulators. Their lines are on
the firmware's GPIO expander, which `modules/platform/rpi-firmware` offers to
deviced with `DeviceControllerEnable(GPIO)`. The regulator owner then drives
the lines through that driver. The Pi 4 host names no pin states.

The CM5 follows the same design for its lines. A driver module serves the
GPIO block, deviced's regulator owner drives the line. Nothing in the
regulator code changed.

## The GPIO blocks: modules/platform/brcmstb-gpio

The BCM2712 has two GPIO blocks with the compatible `brcm,brcmstb-gpio`:
`gio` (`gpio@7d508500`) and `gio_aon` (`gpio@7d517c00`, the always-on block).
The new module binds to both. Each block has `gpio-controller` in its own
node, so deviced uses that node as the GPIO controller and the manifest needs
no `controller-compatibles`.

Register layout, as in Linux's `drivers/gpio/gpio-brcmstb.c`:

- One bank every 0x20 bytes. Inside a bank: ODEN at 0x00, DATA at 0x04,
  IODIR at 0x08 (1 = input). The registers from 0x0c on are for interrupts.
- `brcm,gpio-bank-widths` gives the lines of each bank. `gio_aon` on a CM5
  has `<17 6>`, and the `bcm2712d0` overlay changes it to `<15 6>`.
- The device tree numbers 32 lines per bank whatever the width. Line n is
  bit n % 32 of bank n / 32. `SD_PWR_ON` is line 4, bit 4 of bank 0.

The driver reads and writes one bit at a time and caches nothing. The boot
firmware has set up most lines and still relies on them, for example the RP1
run line (a `gpio-hog` on `gio_aon` line 2). Setup touches no line. ODEN is
never written. For an output the level goes into DATA first and the direction
second, so the line never shows the other level. Details are in
[the module README](../modules/platform/brcmstb-gpio/README.md).

## The pin states: services/deviced/bus/platform/owners/pins.c

Vali has no driver for the BCM2712 pin controllers. Writing one means the
pad and mux register tables of Linux's `drivers/pinctrl/bcm/pinctrl-bcm2712.c`
for both chip steppings (C0 and D0), and none of it could be checked without
hardware. The eMMC host does not need it.

The decision: deviced keeps the eMMC pad pulls as the boot firmware left them,
and counts such a state as met. The decoder is
`services/deviced/firmware/boards/bcm2712-pins.c`. A state is kept when all
of these hold:

- The state node itself has `pins`, and has no subnodes.
- Every entry of `pins` names a dedicated eMMC/SD pad (`emmc_` prefix, for
  example `emmc_cmd`, `emmc_dat0` or `emmc_ds`).
- It has exactly one of `bias-pull-up`, `bias-pull-down` or `bias-disable`,
  without a value.
- It has nothing else besides `phandle`, `linux,phandle` and `name`. A
  `function`, `groups`, `drive-strength` or any other setting needs a driver.

Why this is safe: these pads belong to the SD/eMMC interface alone and have no
function select, so the pull is the only thing a state can set. The boot
firmware runs the interface before Vali starts, to read the boot partition or
to look for one. The kept states also change nothing at run time, so a device
that holds one cannot disturb any other device.

When the platform bus starts, every enabled BCM2712 pin controller gets an
owner. All six compatibles of the Linux driver count (C0, D0 and the AON
blocks), because the bundled `bcm2712-d-rpi-5-b.dtb` names its main controller
`brcm,bcm2712c0-aon-pinctrl`. The pad rule decides what is kept. The owner
accepts only kept states, so every other state of a controller still has no
owner and its device keeps waiting. Acquire and release change no hardware.
Each controller logs one line at boot:

```text
Platform: pin controller pinctrl@7d504100 has no driver, its eMMC pad pulls are kept as the firmware set them
```

A pin controller driver written later must replace this owner, since a node
has one owner.

## Expected boot on a Compute Module 5

1. deviced creates the platform bus. The eMMC host waits only for
   `sd-vcc-reg`.
2. The brcmstb-gpio driver sets up `gio_aon` and enables its GPIO controller.
   The log shows `BRCMSTB-GPIO <id>: serving 2 banks of GPIO lines`.
3. deviced logs `Platform: mmc@fff000 has every dependency owner, binding its
   driver`.
4. The SDHCI driver prepares the host. The regulator sets line 4 of `gio_aon`
   to an output at high. The firmware had it on already (`regulator-boot-on`).

## Raspberry Pi 5

The Pi 5 SD host has the same regulators on `gio_aon` (lines 3 and 4) and the
pull state `emmc_sd_pulls`, which is kept. It also names `emmc_aon_cd_pins`,
which selects the `sd_card_g` function on `aon_gpio5`. That state needs a
pin controller driver, so the Pi 5 SD host still waits after this change.

## Tests

See BUILDING.md, "BCM2712 GPIO blocks and eMMC pin states". In short:
`testing/brcmstb_gpio_test.py` for the driver,
`testing/firmware/pins-test.sh` for the decoder on a synthetic fixture and on
every bundled BCM2712 tree, and `testing/firmware/shared-tree-test.sh` for the
CM5 and Pi 5 boot order through the real deviced request path.
