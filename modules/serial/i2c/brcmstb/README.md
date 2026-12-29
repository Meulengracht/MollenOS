# Broadcom BSC I2C driver

This module is the driver for the I2C controllers behind the DDC lines of the
HDMI ports of the Raspberry Pi 4 and 5. A monitor hands out its EDID (the data
block in which it lists what it can show) over these lines. The design is
stage 1b (mechanism H1) of
[docs/display-modes-hotplug-design.md](../../../../docs/display-modes-hotplug-design.md).

| Board | Compatible | Nodes | Register ranges |
| --- | --- | --- | --- |
| Raspberry Pi 4 (BCM2711) | `brcm,bcm2711-hdmi-i2c` | `i2c@7ef04500`, `i2c@7ef09500` | `bsc` and `auto-i2c` |
| Raspberry Pi 5, Compute Module 5 (BCM2712) | `brcm,brcmstb-i2c` | `i2c@7d508200`, `i2c@7d508280` | one, without a name |

All of them ask for a bus speed of 97500 Hz. The display overlays enable the
nodes (`ddc0`, `ddc1`).

## State

The build puts `brcmstb-i2c.yaml` into every ramdisk since 2026-12-22, so
deviced loads the driver on a Raspberry Pi 4 and 5 whose tree enables the DDC
nodes. The driver tells deviced that its device works as an I2C controller,
which deviced accepts for a device of a device tree since stage 1c part A of
the design (mechanism H11). The boot log then has a line `works as a
controller` for each DDC node, with its I2C node.

The Raspberry Pi 4 and the Compute Module 5 loaded the driver on 2026-12-23,
and both logged the line for each of their two DDC nodes. Nothing asked for a
transfer in those runs, so the driver touched no register.

The display module is the first client (stage 1d of the design). At its start
it reads the EDID of the monitor through `ddc0`, one transfer of two or three
messages for each block (`modules/graphics/bcm-display/module/edid_read.c`).
No board has run a transfer yet. `ddc1` has no client.

## Files

| File | Job |
| --- | --- |
| `device.c`, `device.h` | The block table and setup hooks for the shared controller host in `modules/platform/common`, `BscDeviceTransfer`, which runs a transfer under the lock of the device, and the function that the I2C library calls for each transfer. The host supplies the module entry points, the setup and the teardown. |
| `engine.c`, `engine.h` | The setup of the controller, the steps, the messages and the time limits. |
| `registers.h` | The registers, with the place in Linux each one was read from. |

The I2C contract (`protocols/contracts/i2c.gr`) is answered by the shared I2C
library in `modules/serial/i2c/common`. It checks the calls, keeps the rules for
callers that wait and lets one transfer at a time through.

## Start and first transfer

The start touches no register. It prepares the device, maps its ranges, gives
the device to the I2C library and then enables the I2C controller kind in
deviced. From that moment a client may call, and the library answers. The
display will wait for the enable, so nothing that could stop the driver may come
before it.

The first transfer sets the controller up:

1. It logs the device. An access to a block without its clock can stop the
   machine, and this line is then the last one:

   ```
   brcmstb-i2c: i2c@7ef04500 registers at 0xfef04500 (0x100 bytes) and 0xfef00b00 (0x300 bytes), first access now
   ```

2. On the Raspberry Pi 4 it takes the controller from the HDMI block's own
   EDID reader (one bit in `auto-i2c`), then resets the controller.
3. It sets the width of the data registers and the bus speed.

A setup that fails is logged once. Every transfer then gets `OS_EDEVFAULT`,
and the device stays an enabled controller. The driver goes on.

## Transfers

A transfer is a list of messages. Each has an address, a direction and its
bytes. A START begins the first message, a repeated START each later one, and
one STOP ends the transfer.

A message goes in steps of at most 32 bytes, the size of the eight data
registers. The driver looks at the status every 0.5 ms and sleeps in between.
It takes no interrupt. The Raspberry Pi 4 has none for this controller. The
one of the Raspberry Pi 5 comes later, in `__WaitStep`.

Only the last message may be longer than one step. Linux starts the last step
of a long message in the middle of a transfer without the bit that keeps a
START away. What the hardware makes of that is not known, so the driver
refuses such a transfer with `OS_ENOTSUPPORTED` before it touches the bus. An
EDID read does not need it. The rule also hits the `transfer` call of `i2c.gr`:
a write of more than 32 bytes with a read after it is refused. The contract says
so.

How a transfer ends, and the status the client gets:

| Result | Meaning | Status in `i2c.gr` |
| --- | --- | --- |
| `BSC_RESULT_SUCCESS` | Every byte was moved. | `SUCCESS` |
| `BSC_RESULT_NACK` | No answer to the address, or a refused byte. | see below |
| `BSC_RESULT_TIMEOUT` | A step or its message ran out of time. | `TIMEOUT` |
| `BSC_RESULT_BUSY` | The controller still reported an earlier step. | `TIMEOUT` |

The hardware has one bit for a refused address and a refused byte. The step in
which it comes decides the status:

- In the first step of a message, which sends the address, it is
  `ADDRESS_NACK`. A device that refuses one of the first 32 bytes looks the
  same.
- In a later step of a write it is `DATA_NACK`. Only bytes were sent there. The
  bytes of the steps before it count as written.
- In a later step of a read it is `BUS_ERROR`, as a device has nothing to refuse
  there.

The first failure ends the transfer. Each kind of failure is logged once for a
controller.

## Time limits

- A step has 100 ms, and so does the wait for a free controller before it.
- A message has ten times its time on the wire at the speed of the bus, and at
  least 300 ms. At 97500 Hz a read of 4096 bytes gets 3.78 s. Its 128 steps
  could take 12.8 s without this limit.

The longest answers to the two calls of `i2c.gr` at 97500 Hz. Only the last
message can be longer than 32 bytes, and a message of 32 bytes or less has the
smallest limit, 0.3 s:

| Part | `transfer` | `transfer_list` |
| --- | --- | --- |
| Wait for another transfer (the limit of the contract) | 4 s | 4 s |
| Messages of at most 32 bytes | 1 x 0.3 s | 7 x 0.3 s |
| A read of 4096 bytes | 3.78 s | 3.78 s |
| Sum | 8.08 s | 9.88 s |
| The contract promises | 9.5 s | 11.1 s |

The setup at the first transfer is a few register writes and waits for nothing.
A step that ran out of time is given up with three register writes. Each message
can pass its limit by one sleep of 0.5 ms, plus the time until the job runs
again.

A stop of the driver lets the running transfer end. Calls that still wait then
get `OS_ENOENT` or `OS_ECANCELLED`.

## Tests

```sh
python3 testing/brcmstb_i2c_test.py --mutation-check
```

The suite runs the driver on a model of the controller with an EDID device
behind it. The cases of the contract go through the generated client and server.
No board has run the driver yet.
