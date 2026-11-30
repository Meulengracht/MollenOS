# deviced

deviced is the device manager. It finds the hardware of the machine, keeps a
record of every device, picks a driver for each one from the driver manifests
in the ramdisk, and answers the requests those drivers make about their
devices. Drivers reach it through `protocols/device.gr`. Nearly everything a
driver asks travels through one function of that protocol, `ioctl`, with a
request code from `OSIOCtlRequest` in `librt/libos/include/os/types/device.h`.

This page is a map. It says where things are and which words the code uses.

## Where a request goes

A driver calls a libddk function such as `DeviceSupplySetState`, and libddk
sends an `ioctl`. `core/requests.c` receives it and takes the identity of the
sender from the kernel. `core/devices.c` finds the device record and calls the
`Control` operation of the bus the device sits on. That table of operations is
declared in `include/device-bus.h`, and each bus has one file that fills it in:

- `bus/pci/device.c` for a PCI function.
- `bus/platform/requests/device.c` for a device tree node.
- `bus/rp1/child.c` for a device inside the RP1 chip of a Raspberry Pi 5.

A request about the clocks, supplies or stage of a device, or one that makes
the device a controller, goes on from the bus to `dependency/`.

## Directories

`main.c` registers the protocols, starts the buses, and retries a startup that
did not finish. The buses start from one table of steps in that file, in the
order the table lists them.

`include/` holds the headers that every part uses: the device registry
(`devices.h`), the operations a bus offers for one device (`device-bus.h`), the
driver manifest and the questions a bus asks about the list of drivers
(`drivers.h`), the DMA description of a device (`dma-types.h`), the result
of a startup step (`startup.h`) and the time points that deviced sleeps until
(`time-point.h`).

`core/` works the same for every bus. Bus code uses three of its headers,
`core/publication.h`, `core/io.h` and `core/dma.h`. The other headers in
`core/` are for the files in that directory only. Three of them end in
`-private.h` and hold what the registry, the DMA service and the list of
drivers share between their own files: `device-private.h`, `dma-private.h` and
`drivers-private.h`.

| Files | What they hold |
|---|---|
| `requests.c` | The handlers of the device protocol. |
| `devices.c` | The device registry, and the dispatch of a request to its bus. |
| `drivers.c`, `match.c` | The list of drivers, the choice of a driver for a device, and the start of that driver. |
| `initrd.c`, `configparser.c` | The scan of the ramdisk for driver manifests, and the parser for them. |
| `publication.c` | Registration of a group of devices before any of them gets a driver. |
| `dma.c`, `dma-device.c`, `dma-recovery.c` | The DMA service: which memory a device may reach, and stopping a host after a DMA fault. |
| `io.c` | Register mappings that bus code creates and releases. |

`firmware/` decodes the device tree. `tree/` is the parsed tree itself,
`bindings/` decodes standard device tree bindings, and `boards/` holds what is
true for one vendor's hardware only. The includes go one way: `boards/` builds
on `bindings/`, and both build on `tree/`. Where the PCI decoder needs a
vendor's answer, it asks through the hooks in `bindings/pci.h`.

In `tree/`, each source implements the header with the same name.

| Files | What they hold |
|---|---|
| `tree.c`, `tree.h` | Builds the tree from the blob, counts its references, and finds and walks its node records. `tree-private.h` holds the record layout, for `tree.c` and `resources.c` only. |
| `reader.c`, `reader.h` | Reads the properties of one node: a property by name, `compatible`, a single number. |
| `resources.c`, `resources.h` | The decoded resources of a node: register ranges, address translation through parent buses, and lookup by phandle. |
| `shared-tree.c`, `shared-tree.h` | The one tree of the machine. It is mapped and parsed as a startup step, and every bus reads it. |
| `decode-log.c`, `decode-log.h` | Quiet decoding: log lines that a caller can turn off on its thread. |
| `node.c`, `node.h` | The packed description of one node that a driver can read. |

`bus/pci/` handles PCI.

| Files | What they hold |
|---|---|
| `discovery.c` | Startup enters here. Runs one discovery pass and keeps its state, and attaches each new host (`discovery-private.h`). |
| `discovery-acpi.c`, `discovery-dt.c`, `discovery-legacy.c` | Find the hosts through ACPI, the device tree or the legacy x86 ports. |
| `discovery-ecam.c` | Creates an ECAM host, for ACPI and the device tree alike. |
| `host.c`, `host-private.h` | The list of hosts, and the operations each kind of host implements. `host-private.h` is for `bus/pci` and `hosts/`. Other code asks about a host through the functions in `host.h`. |
| `hosts/` | The kinds of host: `ecam.c`, `legacy.c` and `broadcom/` for the Raspberry Pi 4 and 5. |
| `host-windows.c` | The address windows of a host. |
| `scan.c` | Walks the buses below a host and records each function. |
| `config.c` | Reads and writes configuration space. |
| `registers.h` | The configuration space layout: header offsets, BAR bits, bridge window registers and the MSI-X capability and table entry. |
| `bars.c`, `bar-resources.c`, `bar-assignment.c` | Probing of the BARs of a function, the I/O resources made from them, and addresses for BARs that have none. |
| `device.c` | The requests for one PCI function. |
| `publish.c` | Hands the devices of a host to the registry. |
| `interrupts.c`, `msi.c`, `msix.c`, `msix-device.c` | Interrupt routing, MSI and MSI-X. |
| `dma.c` | The DMA address rules of a host. |
| `function-handlers.c` | Functions that carry a bus of their own. The RP1 is the only one. |
| `strings.c` | Class names for the log. |

`dependency/` holds what a device needs before its driver can use it, and the
code that switches it. Every bus uses this folder, because all of them read
the same device tree. `owners.h` has the locking rule of the folder.

| Files | What they hold |
|---|---|
| `owners.c` | The owners that have registered for a node, for the whole machine, and the dependency lock. `owners.h` declares this list and the operations an owner provides. |
| `consumer/consumer.h` | The record of one device's dependencies. A bus keeps one inside its own record of the device. |
| `consumer/plan.c` | The dependencies of a device, decoded once. |
| `consumer/prepare.c` | `DevicePrepare`, `DeviceStart` and `DeviceStop`: acquiring and releasing the dependencies. |
| `consumer/waiting.c` | Decides whether a device must wait because a dependency has no owner. |
| `consumer/clock.c`, `consumer/supply.c` | What a driver asks about the clocks and supplies of its own device. |
| `controller/controller.c` | A device that works as a GPIO or clock controller for others. `record.h` is its record, for this folder only. |
| `controller/clock-owner.c`, `controller/gpio.c` | The clock owner and the GPIO lines that such a controller offers inside deviced. They change the hardware. |
| `controller/calls.c` | The requests deviced sends to a controller driver, each with a deadline. The GPIO lines and the clock owner reach the driver only through it. |

`bus/platform/` handles the devices that the device tree describes directly.
Code outside the folder includes only `platform.h`. `records.h` holds the
records of the bus and of each device, and the locking rule of the folder. The
sources sit in three folders by role.

| Files | What they hold |
|---|---|
| `lifecycle/startup.c` | The one platform bus. Startup enters here. |
| `lifecycle/bus.c` | Creates, publishes and destroys the bus. |
| `lifecycle/collect.c`, `lifecycle/managed-nodes.c` | One record per device node, and the nodes that are left to other code. |
| `lifecycle/waiting.c` | Holds a device back from its driver while a dependency has no owner, and hands it over once the owner registers. |
| `requests/device.c` | The requests for one device. It takes the bus lock and sorts each request to its handler. |
| `requests/prepare.c` | What the bus adds to `DevicePrepare`, `DeviceStart` and `DeviceStop`: the DMA and interrupt users that must be gone first. |
| `requests/ethernet.c`, `requests/interrupts.c`, `requests/dma.c` | What a driver asks about the Ethernet port, interrupts and DMA of its own device. |
| `owners/regulator.c` | The supply owners of `regulator-fixed` and `regulator-gpio` nodes. They change the hardware. |
| `owners/pins.c` | The pin state owners of the BCM2712 pin controllers. They change no hardware. |

`bus/rp1/` handles the RP1, a PCI function that holds platform devices.

| Files | What they hold |
|---|---|
| `rp1.h` | The PCI function handler of the RP1. This is the only header that code outside `bus/rp1` includes. |
| `bus.h` | The records of the bus and of its children. |
| `registers.h` | The hardware constants of the chip: its PCI identity, the interrupt registers, and the clock, PLL, GPIO and pad registers used by the owners below. |
| `rp1.c` | Finds the children of the RP1 and attaches to its PCI function. |
| `publish.c` | Registers each child with the registry. |
| `child.c`, `child-resources.c` | The requests for one child. Preparation goes on to `dependency/`. |
| `clocks.c` | The owner of the RP1 clock block. It starts the UART and Ethernet clocks. It changes the hardware. |
| `pins.c` | The owner of the pin states of the RP1 GPIO block. It gives the UART0 lines their function. It changes the hardware. |
| `steps.c` | The register steps both owners are made of: map, apply and restore. |
| `serial.c` | The checks of a UART's device tree node before it is prepared. |
| `runtime.c`, `runtime-pci.c`, `runtime-source.c` | Starts and stops the chip, its MSI-X messages and the interrupt source of each child. |
| `interrupt.c`, `completion.c` | The interrupt controller inside the RP1, and the acknowledge that ends a level interrupt of a child. |
| `dma.c` | DMA address rules. |
| `ethernet.c` | The checks of the Ethernet port's device tree node, and the reset pulse for its PHY. |

`bus/legacy/fixed.c` adds the PS/2 controller of a PC, which no bus reports.
It is a startup step of its own.

## Words

Host. The bridge between the CPU and a tree of PCI buses. A function is one
PCI device behind it.

Child. A device inside the RP1.

Publication. Handing device records to the registry. Devices are published in
groups, and no driver is bound until the whole group is registered.

Dependency. Something a device needs before its driver can use it: a clock, a
supply, a reset line. `dependency/owners.h` defines this word and the
five after it.

Owner. The code that switches the dependencies of one device tree node.

Consumer. A device that needs dependencies. `dependency/consumer/consumer.h`
is its record.

Token. What an owner hands out for one device's use of one dependency.

Users. The tokens of an owner that have not been given back.

Prepared. A device whose dependencies are all acquired. `DevicePrepare` does
that and `DeviceStop` undoes it.

Waiting. A device that is published but kept from its driver, because one of
its dependencies has no owner yet.

Controller. A device whose driver switches GPIO lines or clocks for other
devices. See [docs/device-controllers.md](../../docs/device-controllers.md).

Firmware. In this service the word means the description of the hardware that
firmware leaves behind, which is the device tree or the ACPI tables. The driver
for the VideoCore firmware of a Raspberry Pi is a different thing and lives in
`modules/platform/rpi-firmware`.

Clocks and supplies each have two files. The folder says which is which.
`dependency/consumer/clock.c` and `dependency/consumer/supply.c` answer a
driver that asks about the clocks and supplies of its own device.
`dependency/controller/clock-owner.c` and `bus/platform/owners/regulator.c`
are owners, and they change the hardware.

`bus/platform/owners/pins.c` is the one owner that changes no hardware. Vali has no driver
for the BCM2712 pin controllers, so it accepts only the pin states that may
stay as the boot firmware set them: the pulls of the eMMC pads. See
[docs/bcm2712-gpio-and-pins.md](../../docs/bcm2712-gpio-and-pins.md).

## File names

A source file is named after the header it implements or after the prefix of
the functions in it. `bar-resources.c` and `bar-assignment.c` implement
`bars.h`. The `PlatformWaiting` functions are in `lifecycle/waiting.c`. The
files in `dependency/consumer/` all implement `consumer.h`. The
PCI discovery files are named after the method they hold, and declare their
functions in `discovery-private.h`. Where a bus has many files, as
`bus/platform/` does, the folder of a file names its role.

Startup enters each bus through one function: `PciRecoverAndRepublish` in
`bus/pci/discovery.c`, `PlatformEnumerate` in
`bus/platform/lifecycle/startup.c` and `LegacyEnumerate` in
`bus/legacy/fixed.c`.

## Further reading

- [docs/device-controllers.md](../../docs/device-controllers.md): controller drivers.
- [docs/device-supplies.md](../../docs/device-supplies.md): supplies and regulators.
- [docs/rp1.md](../../docs/rp1.md): the RP1.
- [docs/rp1-controllers-design.md](../../docs/rp1-controllers-design.md): a proposal to serve the RP1 clocks, GPIO lines and pin states through owners.
- [docs/bcm2712-pcie.md](../../docs/bcm2712-pcie.md): the PCI host of the Raspberry Pi 5.
- [modules/platform/rpi-firmware/README.md](../../modules/platform/rpi-firmware/README.md): the firmware driver that deviced uses as a GPIO and clock controller.
- [modules/platform/brcmstb-gpio/README.md](../../modules/platform/brcmstb-gpio/README.md): the BCM2712 GPIO block driver that deviced uses as a GPIO controller.
- [docs/bcm2712-gpio-and-pins.md](../../docs/bcm2712-gpio-and-pins.md): the eMMC host of a Compute Module 5, its GPIO line and its pin states.
