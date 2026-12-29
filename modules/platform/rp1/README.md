# RP1 driver

RP1 is the I/O chip of the Raspberry Pi 5 and the Compute Module 5. It sits
behind PCIe as one PCI device (vendor 0x1de4, device 0x0001), and its blocks
(clocks, GPIO, UARTs, Ethernet, USB and more) are register ranges inside that
device. deviced publishes each block as a device of its own on its RP1 bus.

This driver serves two blocks to deviced, as described in
[docs/rp1-controllers-design.md](../../../docs/rp1-controllers-design.md):

- The clock block, `clocks@18000` with the compatible
  `raspberrypi,rp1-clocks`, through the clock contract
  (`protocols/contracts/clock.gr`). deviced starts the clocks that the RP1
  UARTs and the Ethernet controller name.
- The GPIO block, `gpio@d0000` with the compatible `raspberrypi,rp1-gpio`,
  through the GPIO contract (`protocols/contracts/gpio.gr`) and the pin
  contract (`protocols/contracts/pins.gr`). deviced sets the pin states that
  the RP1 UARTs and the Ethernet controller name, and pulses the PHY reset
  line of the Ethernet controller with GPIO requests.

The driver and its manifest are in the ramdisk, and deviced writes no clock,
GPIO or pad register itself. The RP1 bus accepts `DeviceControllerEnable`
with the clock kind from the driver of the clock block, and with the GPIO
and pin kinds from the driver of the GPIO block. deviced then registers a
clock owner for the clock node and a pin owner for the GPIO node, which send
their requests to this driver, and sends its GPIO line requests for the GPIO
node here as well. The RP1 UARTs and the Ethernet controller are published
without a driver until every owner they need is there, and the Ethernet
controller also until the GPIO controller of its PHY reset line works.
Afterwards deviced hands them to their drivers from a separate job.

The manifest `rp1.yaml` matches `raspberrypi,rp1-clocks` and
`raspberrypi,rp1-gpio`, and asks only for `deviceio-access`. It has no
`controller-compatibles` and no `clock-routes`. The clock node has
`#clock-cells = <1>` itself, and the GPIO node has `gpio-controller` and its
pin states as child nodes, so deviced uses the node of each block as the
controller.

## Files

| File | Job |
| --- | --- |
| `device.c` | The block table (`g_blockTypes`), the setup hooks of each kind of block, its clock, GPIO and pin tables of chip functions, and `PLATFORM_CONTROLLER_MODULE`. The shared controller host in `modules/platform/common` supplies the module entry points, the driver contract handlers and the request handlers, which run each chip function under the block's serve lock. |
| `clocks.c`, `clocks.h` | The clock table, the assigned rates of the node, the setup checks and the register work of each request. |
| `gpio.c`, `gpio.h` | The GPIO and pad block (`raspberrypi,rp1-gpio`): range checks, GPIO direction and level calls on CTRL, RIO and the pads, and the pin apply and restore calls. |
| `steps.c`, `steps.h` | Register steps: one read-modify-write with the value it found, and the restore in reverse order. |
| `registers.h` | Register offsets, bit fields and clock numbers. |

## Blocks

deviced starts one driver process and registers each RP1 block that the
manifest matches as a device. The shared host looks for a compatible of the
driver's block table (`g_blockTypes` in `device.c`) in the compatible list
deviced sends with the device. A device without one is refused, and nothing
of it is prepared. Each kind of block brings its own
node decoding, range check, setup checks, restore on teardown, controller
kinds and contract. The table has one entry for the clock block and one for
the GPIO block.

## Clocks

The clock numbers are the cell of a `clocks` reference to the clock node,
as in Linux's `include/dt-bindings/clock/rp1.h`.

| Clock | Name | Kind | Runs from | Rate |
| --- | --- | --- | --- | --- |
| 6 | `pll_sys_pri_ph` | read only | SYS PLL primary output, divided by 2 | 100 MHz |
| 12 | `clk_sys` | read only | SYS PLL primary output | 200 MHz |
| 15 | `clk_uart` | switched | crystal, divider 1 | 50 MHz |
| 16 | `clk_eth` | switched | SYS PLL secondary output, divider 1 | 125 MHz |
| 29 | `clk_eth_tsu` | switched | crystal, divider 1 | 50 MHz |

Any other clock number is refused with `OS_EINVALPARAMS` and a line that
names the number.

Rates are fixed. A read-only clock is never written. The firmware runs it,
and every RP1 block depends on it, so a stop request for it answers `OS_EOK`
and changes nothing.

### Registers

Each clock output has a control register (CTRL) and an integer divider
(DIV_INT). The output runs at its input rate divided by DIV_INT.

| CTRL bits | Field | Use here |
| --- | --- | --- |
| 1:0 | SRC, main input | Read for `clk_sys` only. |
| 9:5 | AUXSRC, auxiliary input | Written on start: 2 (crystal) for `clk_uart`, 0 for `clk_eth` (SYS PLL secondary output) and `clk_eth_tsu` (crystal). |
| 11 | ENABLE | Cleared before the input changes, set last. |
| 28 | ENABLED | Read only. RP1 sets it while the output runs. |

| Clock | CTRL | DIV_INT | DIV_INT bits written |
| --- | --- | --- | --- |
| `clk_sys` | 0x014 | 0x018 | none |
| `clk_uart` | 0x054 | 0x058 | 7:0 |
| `clk_eth` | 0x064 | 0x068 | 31:0 |
| `clk_eth_tsu` | 0x134 | 0x138 | 31:0 |

The SYS PLL registers start at 0x8000 (CS, PWR, FBDIV_INT, FBDIV_FRAC, PRIM,
SEC). The range of the block must reach the end of SEC, 0x8018 bytes. The
bundled trees give 0x10038.

### Setup checks

The checks run once, when the block is set up, and read registers only. The
setup fails before anything is mapped when the parent PCI device is not RP1
or the register range is not memory of at least 0x8018 bytes. The checks on
the SYS PLL do not fail the setup. A check that fails refuses the clocks
that run from that source, and the block still serves the others:

| Check | Clocks refused when it fails |
| --- | --- |
| CS: LOCK set and REFDIV 1. PWR: PD, POSTDIVPD and VCOPD clear. FBDIV_INT 20, FBDIV_FRAC 0. The VCO then runs at 1 GHz from the 50 MHz crystal. | 6, 12, 16 |
| PRIM: POSTDIV1 times POSTDIV2 is 5, for 200 MHz. | 6, 12 |
| SEC: DIV 8 and RST clear, for 125 MHz. | 16 |
| `clk_sys` CTRL: SRC 2 (the SYS PLL). `clk_sys` DIV_INT: 1. | 12 |

The rates of the table are computed from these values. The crystal is taken
to run at 50 MHz. The driver cannot read the crystal node, and the PLL
checks above only give 1 GHz with that crystal.

### Rates in the device tree

The driver reads `assigned-clocks` and `assigned-clock-rates` from its own
node. Each entry of `assigned-clocks` is a phandle and a clock number, and
entry n belongs to rate n. A clock whose rate there differs from its row is
refused, and a clock that the property does not list is served at the rate of
its row. A rate of 0, or an entry past the end of the rates, does not count.
When a clock is listed twice, the last rate counts, as in Linux.

The setup fails when an entry names another node than the clock node, when
the node has entries but no `phandle`, when a length does not fit the layout,
or when there are more rates than clocks. The bundled Pi 5 and Compute Module
5 trees assign 100 MHz to clock 6, 200 MHz to clock 12, 125 MHz to clock 16
and 50 MHz to clock 29, which all match the table.

### Requests

| Request | Answer |
| --- | --- |
| `get_enabled` | A read-only clock runs once its source passed the checks. A switched clock runs when CTRL has ENABLE and ENABLED set, AUXSRC is the input of its row and DIV_INT is 1. A clock that runs from another input or divider counts as stopped, so deviced starts it on the input of its row. |
| `set_enabled(true)` | Starts a switched clock. See below. |
| `set_enabled(false)` | Writes back the values a start found. |
| `get_rate` | The rate of the row while the clock runs as `get_enabled` says, 0 while it does not. |
| `set_min_rate` | 0 is refused with `OS_EINVALPARAMS`. A rate at or below the current one answers `OS_EOK` with the current rate. A higher one answers `OS_ENOTSUPPORTED`. Nothing is written. |

A start runs four register steps on the clock: clear ENABLE (stop), write
AUXSRC (input), write DIV_INT (divider), set ENABLE (start). Switching the
input of a running clock can put a short faulty pulse on its output, which
is why it stops first. Each step saves the value it read. Stopping writes the
saved values back in reverse order, so CTRL and DIV_INT end with exactly the
values found before the start.

After each write the driver reads the register back and compares only the
bits that step clears or sets. Bit 28 is not one of them. It follows ENABLE,
and on a Compute Module 5 it made deviced's first `clk_uart` start fail when
the whole value was compared.

After a start the driver reads CTRL once more. It logs a NOTICE when ENABLED
is set, and a WARNING with the register value when it is not, which means
the input of the clock is stopped.

When a step fails, the steps before it and the failed one are written back,
and the request answers the error. When that restore fails as well, the clock
keeps its saved values with the restore pending. The next start or stop of
that clock, or the teardown, finishes the restore first.

deviced counts the users of each clock
(`services/deviced/dependency/controller/clock-owner.c`). It reads
`get_enabled` for the first user, starts only a clock that is not running,
and stops only a clock it started, after its last user. The driver does not
count. A start of a clock it already started answers `OS_EOK` and writes
nothing, because a second start would replace the saved values. A stop of a
clock it did not start answers `OS_EOK` and writes nothing.

## GPIO block

The block has three register ranges: 0 holds the CTRL and STATUS register
of each line, 1 holds RIO (registered I/O) with its SET and CLR aliases, and
2 holds the pad register of each line. Setup checks that each range is
memory and long enough to reach GPIO 53. Lines are numbered 0 to 53 as in
the tree, in bank 0 (GPIO 0 to 27), bank 1 (GPIO 28 to 33) and bank 2
(GPIO 34 to 53). The block enables `DEVICE_CONTROLLER_GPIO` and
`DEVICE_CONTROLLER_PINS`.

| Request | Answer |
| --- | --- |
| `set_direction` (output) | Drives the level in RIO first, then sets FUNCSEL to GPIO (5) with the output overrides cleared, enables the output in RIO, and enables the pad's output driver and input. |
| `set_direction` (input) | Disables the output in RIO, sets FUNCSEL to GPIO and enables the pad's input. |
| `set_value` | Drives 0 or 1 through RIO. A line whose output is not enabled is refused with `OS_EPERMISSIONS`. |
| `get_value` | The level of the line in RIO. |
| `interrupt_route`, `interrupt_connect`, `interrupt_disconnect` | `OS_ENOTSUPPORTED`: the GPIO table has no such function. |
| `apply` | Takes `gpio<number>`, with the function `gpio` on any line, `uart0` on GPIO 14 to 17 or `vbus1` on GPIO 42 and 43, or no function. Writes the pad (output driver and input on, the bias when one is given), then CTRL (FUNCSEL, output overrides cleared) unless the function is empty. Each write saves the value it found. A pin that is applied already is refused with `OS_EBUSY`. |
| `restore` | Writes the saved values of a pin back in reverse order. A pin with nothing saved answers `OS_ENOENT`. |

When an apply fails, the steps it made are written back. When that fails as
well, the pin keeps a pending restore, which the next apply of the pin or the
teardown finishes first. A GPIO line request saves nothing. The GPIO
contract has no call that gives a line back, so a line stays as the last
request left it.

## Setup and teardown

Setup runs when deviced registers a block:

1. The kind of block from the compatible list deviced sends (the block
   table `g_blockTypes` in `device.c`, searched by the shared host), then
   `DeviceFirmwareNodeRead` for the rates the tree assigns to the clock
   block. A failure stops setup here, before anything is prepared.
2. `DevicePrepare`.
3. `DeviceGetResources`. The parent PCI device must be RP1 and the range must
   pass its check. Only then does `DeviceIoAcquire` map it.
4. The setup checks, which only read registers.
5. The contracts of the block are registered with the module's IPC server
   (once each).
6. The block starts serving requests.
7. `DeviceControllerEnable` with the kinds of the block: the clock kind for
   the clock block, the GPIO and pin kinds for the GPIO block. deviced may
   send a request before this returns, which is why the block already
   serves.

A failed step logs and undoes the steps before it. A failed enable is
handled the same way: the block stops serving, the ranges are released, the
device is stopped and removed. The driver never asks for `DeviceStart`.
Neither block does DMA.

Teardown runs when the module stops (`OnUnload`, from the driver contract's
`stop` or from `exit`), and after a failed setup. It runs the other way:

1. `DeviceControllerDisable` with the kinds of the block. `OS_EBUSY` means a
   device still uses a clock, a pin state or a GPIO line, so the block keeps
   serving and stays listed. `OS_ENOENT` means deviced already ended the
   controller, which counts as done.
2. The block stops serving. A running request finishes first.
3. Every clock the driver started, and every applied pin, or one whose
   restore is pending, is written back, latest first.
4. `DeviceIoRelease`, then `DeviceStop`, which undoes `DevicePrepare`.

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
calls. No request
calls deviced.

## Logging

`RP1 <device id>: serving the clock block, 5 of 5 clocks can be used` when
the block is set up. A WARNING for each failed setup check and each refused
clock, naming the register value or the rates. `RP1 <device id>: clock 15
(clk_uart) runs at 50000000 Hz, control register 0x...` after a start. An
ERROR for every failed step, naming the register and the values.

`RP1 <device id>: serving the GPIO and pin block (54 lines)` when the GPIO
block is set up. A WARNING for a pin name, function or line the block does
not take, and for a pin that is applied already. An ERROR for a failed pin
step or direction change, naming the register offset or the line.

## Tests

`python3 testing/rp1_clocks_test.py --mutation-check` builds the driver's
sources on the host with a model of the clock registers and fakes for
deviced, and runs them under ASan and UBSan. It also compiles the sources for
i386, AMD64 and AArch64 with the Vali compiler when it is installed.
`python3 testing/rp1_gpio_pins_test.py --mutation-check` does the same for
the GPIO block, with a model of the CTRL, RIO and pad registers.
