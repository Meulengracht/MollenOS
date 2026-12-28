# DesignWare I2C driver

This module is the driver for the I2C controllers in Intel PC chipsets. Each is a PCI function with
an LPSS block (Intel's name for the block around its serial controllers) and an I2C core from
Synopsys, the DesignWare core. The first use is the touchpad of a Dell XPS 15 9570. The design is
stage T3 of [docs/x86-i2c-touchpad-design.md](../../../../docs/x86-i2c-touchpad-design.md).

The manifest names the four controllers of the Cannon Lake PCH-H, `8086:a368` to `8086:a36b`. Another
chipset may have another source clock, so an ID is added with the machine that tests it.

No machine has run the driver yet.

## Files

| File | Job |
| --- | --- |
| `main.c` | The entry points of the module and the calls of deviced. |
| `controller.c`, `designware-i2c.h` | Start and stop of a controller, and its transfers. |
| `engine.c`, `engine.h` | The registers: LPSS block, core, FIFOs. |
| `transfer.c`, `transfer.h` | What is refused, the time limit, and what is reported after a failure. |
| `timing.c`, `timing.h` | The timing of the clock line. |
| `interrupt.c`, `interrupt.h` | The fast handler and its setup. |
| `registers.h` | The registers, with their source in Linux. |

The I2C contract (`protocols/contracts/i2c.gr`) is answered by the shared I2C library in
`modules/serial/i2c/common`.

## Start

deviced has switched the function on and given it its BAR before the driver hears of it.

1. Prepare the device and map BAR0.
2. Take the timing from the ACPI node (below).
3. Log the device. An access to a function without its clock can stop a machine, and this line is then
   the last one.
4. Check that the LPSS block belongs to an I2C controller. Reset it and write the address of BAR0 into it.
5. Check the type of the core, read the size of its FIFOs and set it up. It stays disabled.
6. Set up the interrupt.
7. Serve the controller, then tell deviced. deviced starts the drivers of the devices that wait for it.

A good start logs two debug lines:

```
designware-i2c: 0:0:21.1 registers at 0x4010101000, first access now
designware-i2c: 0:0:21.1 LPSS 0x100, core 0x44570140 version 0x3132312a, FIFO 64/64, 400 kHz, FMCN: high 136, low 266, hold 0x1e
```

A step that fails logs one error line, and the driver gives the device back.

## Timing

The bus always runs at 400 kHz. The I2C contract carries no speed. 400 kHz is right for the touchpad
of the Dell XPS 15 9570 that the driver was written for. On another machine of the family firmware may ask
for 100 kHz or 1 MHz, and the driver does not notice. The method `FMCN` of the ACPI node returns
three numbers: how many cycles of the source clock the clock line is high, how many it is low, and how
long the data line stays after the clock falls. What it does not give is computed as in Linux. For the
216 MHz clock of these chipsets that is 191, 345 and 50. Standard speed (100 kHz, `SSCN`) is there and
tested, but nothing selects it.

## A transfer

All messages of a transfer go into one queue. The driver fills the transmit FIFO with commands, one for
each byte, and marks the first byte of every later message with a repeated START and the very last byte
with STOP. The interrupt then wakes the module to take the bytes that came in and to add more commands.
The fast handler only turns the events of the core off and signals the module.

The core is disabled after every transfer. Its target address can only change while it is disabled, so
all messages of a transfer must have the same address. A list with more than one is refused with
`OS_ENOTSUPPORTED`, and nothing is sent.

| End of a transfer | Status in `i2c.gr` | Line |
| --- | --- | --- |
| The STOP that the driver asked for | `SUCCESS` | none |
| No answer to the address | `ADDRESS_NACK` | debug |
| A refused byte | `DATA_NACK` | debug |
| Another controller took the bus | `ARBITRATION_LOST` | warning |
| A STOP that came early, a FIFO error, another abort | `BUS_ERROR` | warning |
| The time limit, or a bus that does not become free | `TIMEOUT` | warning |

Each line is logged once for a controller. After a failure the core does not say which message it was.
The driver counts only the messages that surely ended: those before the last byte that came in.

The time limit is one second, or the sum of what the contract gives each message when that is more. At
the limit the core is aborted and set up again. When it does not turn off, the LPSS block resets it.
When that fails too, the controller is given up, and its transfers get `OS_EDEVFAULT`.

A transmit FIFO that runs empty in the middle of a transfer has one of two effects, depending on how the
core was built. It holds the clock line until the next command, or it sends a STOP. The registers don't
tell which kind a core is. The second kind ends a transfer early when the module comes too late. With a
FIFO of 64 entries the module has 0.7 ms at least at 400 kHz. The warning about an early end is the sign for it.

## Interrupt

The driver uses the INTx line of the function, a level line that other functions may share. The kernel
asks the handlers of a line one after the other and stops at the first that takes the interrupt. So the
handler looks only at the events that are on. It leaves an interrupt alone when the core is disabled or
none of those is pending.

## Tests

`python3 testing/designware_i2c_test.py --mutation-check` (BUILDING.md, "DesignWare I2C driver").
