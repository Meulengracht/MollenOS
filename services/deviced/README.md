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
order the table lists them. CMake gates the platform-specific libraries with
`VALI_BUILD_FEATURE_DEVICETREE`, `VALI_BUILD_FEATURE_RPI` and
`VALI_BUILD_FEATURE_ACPI`. Non-RPi builds link `firmware/boards/none.c` and
`bus/pci/hosts/broadcom-stub.c` instead of the Broadcom and RP1 code.

`include/` holds the headers that every part uses: the device registry
(`devices.h`), the operations a bus offers for one device (`device-bus.h`), the
driver manifest and the questions a bus asks about the list of drivers
(`drivers.h`), the DMA description of a device (`dma-types.h`), the result
of a startup step (`startup.h`) and the time points that deviced sleeps until
(`time-point.h`).

`core/` works the same for every bus. Bus code uses four of its headers,
`core/publication.h`, `core/io.h`, `core/dma.h` and `core/interrupt-leases.h`.
The other headers in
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
| `interrupt-leases.c` | Which driver holds which fixed interrupt line, for the platform bus and the ACPI device bus: the checks of a reservation, the attach, enable, disable and release. |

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
| `node.c`, `node.h` | The packed description of one node that a driver can read, alone or with the nodes below it down to three levels. |

`firmware/acpi/` holds ACPICA in deviced (docs/acpi-device-bus-design.md). It
is built where the build has ACPI support, and links `libacpi-user`, ACPICA
built for userspace. `tables.c` is the startup step `AcpiTablesStart`: it
starts ACPICA's table manager from the RSDP address that `FirmwareQuery`
gives, reads every table through `FirmwareMemoryMap` and logs one summary
line (`acpi: N tables from RSDP ...`).

deviced runs the one AML interpreter of the system. The kernel runs no AML
(stage A5 of docs/acpi-device-bus-design.md). The startup step
`AcpiNamespaceStart` (`namespace.c`) loads the namespace on the AML thread:

| File | Job |
| --- | --- |
| `namespace.c`, `namespace.h` | The AML thread, its request queue and the queue of work ACPICA defers (`AcpiOsExecute`). The AML thread is a detached job with a 64 KiB stack, so it runs on an execution unit of its own, and each kind of request has a deadline: a caller that gives up gets `OS_ETIMEOUT`, and a request lives on the heap, so the AML thread frees one that was running when its caller gave up. The namespace setup: the SCI (x86, prepared on the main unit before the AML thread starts), ECAM for AML, the SystemMemory handler, `AcpiLoadTables`, `_OSI`, `AcpiEnableSubsystem`, `_INI`, `_OSC`, then the PCI root scan. Counts the `_INI` and `_STA` methods that fail, which do not stop the setup. |
| `osl.c` | The `_OSI` strings and the platform `_OSC` handshake. |
| `events.c` | The notify and global event handlers, which only log for now. On x86 with the SCI: the wake GPEs from `_PRW`, `AcpiUpdateAllGpes`, the fixed power button (logged) and turning it off before S5. |
| `sci.c`, `sci.h` | The SCI of x86 (D8): the PM1 and GPE event blocks, the SCI line with its fast handler, and the SCI job, which runs ACPICA's SCI handler. `sci.h` describes the page shared with the fast handler and the rules both sides follow. |
| `sci-registers.c` | The fast handler of the SCI and deviced's side of those rules: the enable values ACPICA sees, its writes, and the give-back of masked events. Holds no ACPICA, so `testing/acpi/sci_test.py` checks it against every interleaving. |
| `sci-event.c` | The event the fast handler signals and the I/O set the SCI job waits on. |
| `pci-roots.c` | The PCI roots, their bus ranges and windows, and the answer to the PCI query. |
| `pci-dma.c` | `_CCA` and `_DMA` of a root, combined with what the kernel's tables say (`FirmwareDmaQuery`). |
| `pci-routing.c` | `_PRT` and the link devices of PCI interrupt routes. On x86 a link that firmware set up keeps its IRQ, and every other link gets the IRQ with the lowest penalty, as Linux's `pci_link.c` picks it. |
| `pci-config.c` | PCI configuration space for AML, through ECAM from the MCFG. Each access registers and maps one page as device I/O. Refuses every access once the caller of the namespace load gave up. |
| `devices.c`, `devices.h` | The namespace walk of the ACPI device bus (`AcpiNamespaceListDevices` queues it on the AML thread). It reads the path, `_STA`, `_HID`, `_CID`, `_UID`, `_ADR` and `_DEP` of each device, the `_CRS` of a device that may be the SPCR or DBG2 console, and gives each device its role. `devices.h` holds no ACPICA, so the bus can include it. |
| `evaluate.c`, `evaluate.h` | Evaluates one object of a device for the device's driver (`OSIOCTLREQUEST_ACPI_EVALUATE`, `ddk/devices/acpi-evaluate.h`). `AcpiEvaluateCheckRequest` checks the name and the packed arguments before the AML thread is asked. `AcpiNamespaceEvaluate` (`namespace.c`) queues the evaluation with a deadline of 5 seconds. On the AML thread `AcpiEvaluateRun` finds the object, runs it and packs the result. `evaluate.h` holds no ACPICA, so the bus can include it. |
| `acpica.h` | The ACPICA headers as deviced includes them (`acpi.h` and the userspace platform header `acvaliu.h`). |

CMake builds these files in every build with ACPI support
(`VALI_BUILD_FEATURE_ACPI`).
`bus/pci/acpi-query.c` sends the PCI code's queries to the AML thread.
`testing/acpi/kernel_no_aml_test.py` checks that the kernel runs no AML and
that only `firmware/acpi/` calls ACPICA in deviced,
`testing/acpi/namespace_test.py` runs the namespace code with the real ACPICA
and synthetic DSDTs, and `testing/acpi/osl_user_test.py` runs the OS layer and
the table step.

Only the AML thread calls ACPICA, with two exceptions on x86: ACPICA's SCI
handler runs on the SCI job (`sci.c`), as ACPICA runs it at interrupt level
next to the interpreter, and `AcpiSciPrepare` reads the FADT on the startup
job, which the table step parsed there. The AML thread runs on its own
execution unit, a kernel thread of its own. On x86 a new port window reaches
the port map of the other unit only when that unit's thread is switched in,
so a window is acquired by the unit that uses it, or while the other unit
sleeps (the port window rule in `sci.c`). The SCI event and its I/O set are
created on the main unit too, as libc's table of descriptors has no lock:
the AML thread never uses a libc descriptor. Every ACPICA call is in a file of
`firmware/acpi/`, and the code elsewhere only queues requests: `main.c` and
`bus/pci/acpi-query.c` through `namespace.h`, the ACPI device bus through
`devices.h` and `evaluate.h`. `kernel_no_aml_test.py` fails if a deviced file outside
`firmware/acpi/` calls ACPICA or includes one of its headers.

`bus/acpi/` is the ACPI device bus (stage B1 of
docs/acpi-device-bus-design.md), the startup step `AcpiBusEnumerate` after
the PCI step. It exists in every build with ACPI. `bus.c` asks the AML
thread for the list of namespace devices and publishes a root device "ACPI
namespace" and below it one `AcpiDevice_t` (`ddk/devices/acpi.h`) for each
device with a `_HID` that `_STA` does not hide. The description holds the
identity only: the IDs, `_UID`, `_STA` and the path. Devices with only
`_ADR` (PCI root ports, USB hubs and ports) are companions of the nearest
device above them with a `_HID` and are not published. PCI roots and links,
containers, processors, the GED and the Windows power engine plug-in are
skipped. The SPCR or DBG2 console and the timers and interrupt controller of
a PC are published with `ACPI_DEVICE_KERNEL_MANAGED`, and the registry never
gives such a device to a driver. No driver is bound to any of them before
stage B3. `testing/acpi/acpi_bus_test.py` runs the walk and the bus with the
real ACPICA.

A driver of an ACPI device can ask for one object of its own device to be
evaluated (`OSIOCTLREQUEST_ACPI_EVALUATE`, with the calls of
`ddk/devices/acpi-evaluate.h`). This replaced, on 2026-12-21, the plan of
reading every value a driver needs in the walk (I7 and I11 of
docs/acpi-input-design.md). The I2C HID driver evaluates the HID over I2C
`_DSM` of its device with it, and the GENI I2C driver `CLKD`. The walk reads
neither, and the connections answer no longer carries them. The rules:

- The name is one name segment: `_DSM`, or a name that does not start with
  an underscore (a vendor name such as `CLKD`). Every other reserved name is
  refused with `OS_EPERMISSIONS` before the AML thread is asked. The bus
  decides when `_INI`, `_STA`, `_CRS` and the power methods run (D22).
- The object must be a direct child of the device. ACPICA does not search
  the levels above for a single name segment, and the parent of the object
  found must be the device. ACPICA's lookup answers the method of a method
  alias, so an alias never runs a method of another device. An object that
  is not a method, an integer, a string, a buffer or a package is refused.
- Up to 4 arguments go in, and the result comes back, in the 1024 bytes of
  the request, packed as the header describes. A result that does not fit
  or holds another kind of value is refused with `OS_ENOTSUPPORTED`, never
  cut. Failing AML answers `OS_EDEVFAULT` with the ACPICA status in the log.
- `bus/acpi/device.c` answers the request without the device lock, so the
  wait for the AML thread holds up no other request of the device. A state
  under the device lock lets one evaluation per device run at a time, and a
  second one answers `OS_EBUSY`.
- The deadline is 5 seconds from when the request is queued. A request that
  waits behind a slow one can time out without having run. One that runs
  when its deadline passes still runs to its end, and its result is dropped.
  Either way the driver gets `OS_ETIMEOUT`, nothing is written to it later,
  and it may send the request again.

A method runs with deviced's rights. Today it reaches memory through the
SystemMemory handler of the OS layer, PCI configuration space through
`pci-config.c` and, on x86, I/O ports through ACPICA's own SystemIO handler
and the port windows of the OS layer. A region of any other space (an
embedded controller, GPIO, a serial bus) has no handler, and AML that
touches one fails.
`testing/acpi/acpi_bus_test.py` runs the evaluation through the bus, the AML
thread and ACPICA (`acpi_bus_evaluate.py`).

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
the same device tree. `owners.h` has the locking rule of the folder: no
request to a driver and no wait happens with the dependency lock or a bus
lock held, and each controller or regulator list has an operation lock
instead. `consumer/consumer.h` has the rule for the record of one device: a
request marks its device busy and runs without the lock of its bus.

| Files | What they hold |
|---|---|
| `owners.c` | The owners that have registered for a node and a kind of dependency, for the whole machine, and the dependency lock. One node can have an owner for each kind, for example a clock owner and a reset owner. `owners.h` declares this list and the operations an owner provides. |
| `owners/regulator.c` | The supply owners of `regulator-fixed` and `regulator-gpio` nodes. They change the hardware through the internal GPIO line interface. |
| `consumer/consumer.h` | The record of one device's dependencies. A bus keeps one inside its own record of the device. |
| `consumer/plan.c` | The dependencies of a device, decoded once. |
| `consumer/prepare.c` | `DevicePrepare`, `DeviceStart` and `DeviceStop`: acquiring and releasing the dependencies. |
| `consumer/waiting.c` | Decides whether a device must wait because a dependency has no owner, queues the binding job when owners arrive, and notifies other registered buses after a controller enable. |
| `consumer/clock.c`, `consumer/supply.c` | What a driver asks about the clocks and supplies of its own device. |
| `consumer/requests.c` | `DmConsumerRequest`: the one handler for the requests of a driver that reach its device's dependencies (stage, device reset, clock, supply, controller and GPIO line requests). The platform bus and the RP1 bus both call it, each with its own rules. |
| `consumer/gpio-line.c` | The GPIO line request of a driver: set or read a line that the device's own node or a node below it names. See "GPIO lines of a driver" in docs/device-controllers.md. |
| `controller/controller.c` | A device that works as a GPIO, clock, pin or reset controller for others. `record.h` is its record, for this folder only. `DmControllerInUse` reports whether a controller still has active users. |
| `controller/clock-owner.c`, `controller/gpio.c`, `controller/pins-owner.c`, `controller/reset-owner.c` | The clock owner, the GPIO lines and the GPIO line owner, the pin-state owner and the reset owner that such a controller offers inside deviced. They change the hardware through the controller's driver. The GPIO line owner changes none: it keeps a device that names lines of the controller a user of it. |
| `controller/calls.c` | The requests deviced sends to a controller driver, each with a deadline. The GPIO lines, the clock owner, the pin-state owner and the reset owner reach the driver only through it. |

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
| `requests/device.c` | The requests for one device. It takes the bus lock, answers what only the bus knows, and passes every request that reaches the device's dependencies to `DmConsumerRequest`. |
| `requests/prepare.c` | The rules the bus gives `DmConsumerRequest`: the DMA and interrupt users that must be gone before a stop, the controller kinds it allows, and the release of its waiting devices. |
| `requests/interrupts.c`, `requests/dma.c` | What a driver asks about the interrupts and DMA of its own device. |
| `owners/pins.c` | The pin state owners of the BCM2712 pin controllers. They change no hardware. |

`bus/rp1/` handles the RP1, a PCI function that holds platform devices.

| Files | What they hold |
|---|---|
| `rp1.h` | The PCI function handler of the RP1. This is the only header that code outside `bus/rp1` includes. |
| `bus.h` | The records of the bus and of its children. |
| `registers.h` | The hardware constants of the chip: its PCI identity and the interrupt registers. |
| `rp1.c` | Finds the children of the RP1 and attaches to its PCI function. |
| `publish.c` | Registers each child with the registry. |
| `child.c`, `child-resources.c` | The requests for one child. Its resources and firmware description are answered here. Every request that reaches its dependencies goes to `DmConsumerRequest`, with the rules of the RP1 bus. |
| `waiting.c` | Holds a child back from its driver until every dependency of its plan has an owner. Every child has the plan of its own node. A child that names a clock, pin state or GPIO line of the clock block or the GPIO block waits for them, which the driver `modules/platform/rp1` serves as clock, GPIO and pin controllers: on the bundled trees the UARTs, the Ethernet MAC, `usb@200000` (its VBUS pin state), `adc@c8000` and `dma@188000`. |
| `runtime.c`, `runtime-pci.c`, `runtime-source.c` | Starts and stops the chip, its MSI-X messages and the interrupt source of each child. |
| `interrupt.c`, `completion.c` | The interrupt controller inside the RP1, and the acknowledge that ends a level interrupt of a child. |
| `dma.c` | DMA address rules. |

`bus/legacy/fixed.c` adds the PS/2 controller of a PC, which no bus reports.
It is a startup step of its own.

## Where chip register code lives

deviced decides what to switch for a device. Writing the registers of a chip
belongs in a driver module. The rule:

- An owner inside deviced may combine what controllers offer, or change
  nothing. `dependency/owners/regulator.c` switches supplies through the
  lines of a GPIO controller and maps no register. `bus/platform/owners/pins.c`
  only accepts the BCM2712 pin states that stay as the boot firmware set them.
- Code that maps the registers of a device and writes them is a driver module
  under `modules/platform`, such as `rp1` or `brcm-soc`.
- Exceptions, because deviced needs them to find devices at all: the PCI host
  bridges (with the PCI configuration of the functions behind them), the RP1
  bus function, and the ACPI SCI (with the registers that AML reaches through
  ACPICA, since the AML interpreter runs in deviced).

Every step of the plan decided on 2026-12-20 is built. The HDMI dvp block
and the pm block moved into `modules/platform/brcm-soc`. The driver serves
the dvp block through the reset contract and the clock contract (`clock.gr`,
for its two clock gates), and the pm block through the power domain contract
(`power_domain.gr`) and the reset contract. deviced has no code for either
block any more. `bus/platform/owners` holds only `pins.c`, which writes
nothing. What deviced still knows about the Pi 4 trees, a range that the tree
gives too short and the clocks of the pm node, sits in
`firmware/boards/bcm.c` and touches no register. Section 7 of
[docs/rp1-controllers-design.md](../../docs/rp1-controllers-design.md) has the
details.

## Words

Host. The bridge between the CPU and a tree of PCI buses. A function is one
PCI device behind it.

Child. A device inside the RP1.

Publication. Handing device records to the registry. Devices are published in
groups, and no driver is bound until the whole group is registered.

Dependency. Something a device needs before its driver can use it: a clock, a
supply, a reset line, or the controller of a GPIO line that its driver
sets. `dependency/owners.h` defines this word and the five after it.

Owner. The code that switches the dependencies of one device tree node.

Consumer. A device that needs dependencies. `dependency/consumer/consumer.h`
is its record.

Token. What an owner hands out for one device's use of one dependency.

Users. The tokens of an owner that have not been given back, and the
reservations of acquires that still run.

Operation lock. The lock that one controller record, or the regulators of one
device tree, hold across one operation, the requests to the driver and the
waits included. Only operations on the same controller or the same
regulators wait for each other. See `dependency/controller/record.h`.

Prepared. A device whose dependencies are all acquired. `DevicePrepare` does
that and `DeviceStop` undoes it.

Waiting. A device that is published but kept from its driver, because one of
its dependencies has no owner yet.

Busy. A device of the platform bus or the RP1 bus whose driver has a request
running. The request marks the device busy and runs without the lock of the
bus, so a slow request holds up no other device. A second request for a busy
device waits until it is idle again. See `dependency/consumer/consumer.h`.

Driver ended. A device whose driver process has ended while deviced undoes
what the driver left behind (`DmDeviceDriverEnded` in
`core/device-private.h`). New requests, DMA binds and driver lookups are
turned away until the device is unbound. See "When a driver ends".

Controller. A device whose driver switches GPIO lines or clocks for other
devices. See [docs/device-controllers.md](../../docs/device-controllers.md).

Firmware. In this service the word means the description of the hardware that
firmware leaves behind, which is the device tree or the ACPI tables. The driver
for the VideoCore firmware of a Raspberry Pi is a different thing and lives in
`modules/platform/rpi-firmware`.

Clocks and supplies each have two files. The folder says which is which.
`dependency/consumer/clock.c` and `dependency/consumer/supply.c` answer a
driver that asks about the clocks and supplies of its own device.
`dependency/controller/clock-owner.c` and `dependency/owners/regulator.c`
are owners, and they change the hardware.

`bus/platform/owners/pins.c` is the one owner that changes no hardware. Vali has no driver
for the BCM2712 pin controllers, so it accepts only the pin states that may
stay as the boot firmware set them: the pulls of the eMMC pads. See
[docs/bcm2712-gpio-and-pins.md](../../docs/bcm2712-gpio-and-pins.md).

## When a driver ends

deviced asks processd for the `child_exited` event of every driver process it
starts (`protocols/process.gr`). processd sends it once the process is gone.
The handler only queues a job (`DmHandleDriverExit` in `core/drivers.c`),
which:

1. Finds the driver by its process handle and checks the principal. The
   driver becomes `DmDriverState_EXITED` and is never started again. It
   stays in the list of started drivers, but the lookups by endpoint and the
   shutdown leave it out.
2. Logs one line with the driver, the process, the exit code, whether it
   crashed and its number of devices. It is a notice for exit code 0 without
   a crash and an error otherwise.
3. Runs `DmDeviceDriverLost` (`core/devices.c`) for each device of the
   driver: new requests are turned away, the requests that run inside
   deviced return, the DMA lease goes once the kernel's idle event is read,
   the bus undoes what the driver set up (`DriverLost` in
   `include/device-bus.h`), and the driver of the device is cleared. Each
   device logs one notice line when it is unbound.

The device stays registered without a driver. A later driver refresh may bind
another driver to it. When a request of the ended driver never returns
inside deviced (30 seconds), its bus callback may still run, so nothing is
undone: the device stays in the driver ended state with its driver, and keeps
turning requests, binds and driver lookups away. Only its removal ends that.

A driver that ends with DMA open makes the kernel close every binding of its
recovery group and ask deviced to stop the group. Each PCI function is a
recovery group of its own, so no other function of the PCI host loses its
DMA. The PCI bus stops the group by turning the function's bus mastering off
(`__PciStopDma`). The stop completes, the kernel cleans the group, and the
lease and what it guards are released. The function then refuses every later
DMA bind with `OS_ECANCELLED`, as a stopped host does, until it is removed:
it may still hold the ring and buffer addresses of the driver that ended, and
with its bus mastering on again it could write into memory that now belongs
to someone else before a new driver has reset it. Nothing resets a function
today.

The children of the RP1 share its PCI function, and so its requester ID, and
are one recovery group named by that function. Turning its bus mastering off
would stop every child, and nothing would turn it on again, so that group
cannot be stopped. Its lease is kept with a warning, but only the RP1
children are blocked. Platform and ACPI devices form one group per bus, which
cannot be stopped either.

A DMA lease that stays at the cleanup, because its host cannot stop its
hardware or the wait ran out, may still be released later by DMA recovery.
deviced then clears the saved principal of the binding, as the driver of the
device has changed, so a later driver can pass the assignment check
(`__ReleaseIdleLeases` in `core/dma-recovery.c`). Nothing restarts the ended driver, the devices that the
driver itself registered stay as they are, and the devices that use an ended
controller are not told. During a system shutdown the devices of a driver
that ends are left as they are.

Before this cleanup, the driver of a device is set once and never changes.
Code that relies on that (the driver check of a request, the saved principal
of a DMA binding) now relies on this: the driver is cleared only by the
cleanup, after the process has ended and the last request of the driver has
returned.

A process that ends without reporting its exit to processd sends no event,
and its devices keep the driver (`child_exited` in `protocols/process.gr`).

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
- [modules/platform/brcm-soc/README.md](../../modules/platform/brcm-soc/README.md): the driver for the blocks of the BCM2711 and BCM2712. Today it serves the BCM2712 GPIO blocks, which deviced uses as GPIO controllers.
- [docs/bcm2712-gpio-and-pins.md](../../docs/bcm2712-gpio-and-pins.md): the eMMC host of a Compute Module 5, its GPIO line and its pin states.
