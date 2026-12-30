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
- `bus/acpi/device.c` for a device of the ACPI device bus.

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
| `pci-roots.c` | The PCI roots, their bus ranges and windows, the ACPI node of a PCI function, and the answer to the PCI query. |
| `pci-motherboard.c` | The address ranges that the motherboard devices use (`PNP0C01`, `PNP0C02`). A new PCI address must keep out of them. |
| `pci-dma.c` | `_CCA` and `_DMA` of a root, combined with what the kernel's tables say (`FirmwareDmaQuery`). |
| `pci-routing.c` | `_PRT` and the link devices of PCI interrupt routes. On x86 a link that firmware set up keeps its IRQ, and every other link gets the IRQ with the lowest penalty, as Linux's `pci_link.c` picks it. |
| `pci-config.c` | PCI configuration space for AML. An access goes through the registered PCI host that covers the bus. Without such a host it registers and maps one page of the ECAM window from the MCFG as device I/O, for that access only, and on x86 it uses the legacy ports when the MCFG does not cover the bus. Refuses every access once the caller of the namespace load gave up. |
| `devices.c`, `devices.h` | The namespace walk of the ACPI device bus (`AcpiNamespaceListDevices` queues it on the AML thread). It reads the path, `_STA`, `_HID`, `_CID`, `_UID`, `_ADR` and `_DEP` of each device, the `_CRS` of a device that may be the SPCR or DBG2 console, and gives each device its role. `devices.h` holds no ACPICA, so the bus can include it. |
| `evaluate.c`, `evaluate.h` | Evaluates one object of a device for the device's driver (`OSIOCTLREQUEST_ACPI_EVALUATE`, `ddk/devices/acpi_evaluate.h`). `AcpiEvaluateCheckRequest` checks the name and the packed arguments before the AML thread is asked. `AcpiNamespaceEvaluate` (`namespace.c`) queues the evaluation with a deadline of 5 seconds. On the AML thread `AcpiEvaluateRun` finds the object, runs it and packs the result. `evaluate.h` holds no ACPICA, so the bus can include it. |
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
created on the main unit too, where the SCI job waits on them. The AML thread
has no use for a libc descriptor. It may use one, as libc locks its table of
descriptors. Every ACPICA call is in a file of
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
gives such a device to a driver. `bus-log.c` logs what was found and
published, with the DMA routes and the waiting devices. It only reads, and
its header lists the lines in the order they are printed in. The other devices
get a driver whose manifest names one of their ACPI IDs (`core/match.c`), such
as the xHCI, PL011, PS/2 and TLMM drivers. `testing/acpi/acpi_bus_test.py`
runs the walk and the bus with the real ACPICA.

A driver of an ACPI device can ask for one object of its own device to be
evaluated (`OSIOCTLREQUEST_ACPI_EVALUATE`, with the calls of
`ddk/devices/acpi_evaluate.h`). This replaced, on 2026-12-21, the plan of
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
thread and ACPICA (`acpi_bus_evaluate.py`). The driver of a PCI function can send
the same request for the ACPI node of its function (see "The ACPI node of a PCI
function" below).

`bus/pci/` handles PCI.

| Files | What they hold |
|---|---|
| `discovery.c` | Startup enters here. Runs one discovery pass and keeps its state, and attaches each new host (`discovery-private.h`). |
| `discovery-acpi.c`, `discovery-dt.c`, `discovery-legacy.c` | Find the hosts through ACPI, the device tree or the legacy x86 ports. |
| `discovery-ecam.c` | Creates an ECAM host, for ACPI and the device tree alike. |
| `host.c`, `host-private.h` | The list of hosts, and the operations each kind of host implements. `host-private.h` is for `bus/pci` and `hosts/`. Other code asks about a host through the functions in `host.h`. |
| `hosts/` | The kinds of host: `ecam.c`, `legacy.c` and `broadcom/` for the Raspberry Pi 4 and 5. |
| `host-windows.c` | The address windows of a host, and the ranges that ACPI names but that can't be used as windows. |
| `scan.c` | Walks the buses below a host and records each function. |
| `config.c` | Reads and writes configuration space. |
| `registers.h` | The configuration space layout: header offsets, BAR bits, bridge window registers and the MSI-X capability and table entry. |
| `bars.c`, `bar-resources.c`, `bar-assignment.c` | Probing of the BARs of a function, the I/O resources made from them, and addresses for BARs that have none. |
| `bar-placement.c` | The search for such an address on an ACPI host, which keeps out of everything that firmware uses. It writes nothing. |
| `bridge-windows.c` | Opens the memory windows of bridges that firmware left closed when a BAR behind them needs one, and turns the forwarding of bridges on. ACPI hosts only. |
| `firmware-setup.c` | Records what firmware set up on an ACPI host, and names each BAR without an address that works. |
| `kept-out-ranges.c` | The ranges inside the windows of a host that a new address must keep out of: memory, motherboard registers, ECAM and the fixed addresses of a PC. |
| `device.c` | The requests for one PCI function. |
| `publish.c` | Hands the devices of a host to the registry. |
| `interrupts.c`, `msi.c`, `msix.c`, `msix-device.c` | Interrupt routing, MSI and MSI-X. |
| `dma.c` | The DMA address rules of a host. Device addresses for translated DMA stay out of its windows and of the ranges that were left out. |
| `isolation.c` | The checks that decide how a function behind an IOMMU gets a translated DMA domain: the bridge rule, the ACS rule, and the group of functions that must share one domain. |
| `acpi-query.c` | Sends the PCI code's queries about roots, interrupt routes, DMA and ACPI nodes to the AML thread, and the evaluation of an object of a node. |
| `power.c`, `power.h` | Switches a function on before its driver starts. |
| `acpi-node.c`, `acpi-node.h` | The ACPI node of a function: finding it, and what the function's driver can do with it. |
| `function-handlers.c` | Functions that carry a bus of their own. The RP1 is the only one. |
| `strings.c` | The table of class names, for the log and the device records. |

The ACPI roots come from `firmware/acpi/pci-roots.c`. A fault in the `_CRS` of
a root costs as little as possible. A window with a wrong length keeps the
BARs that firmware placed in it. A range that can't be a window is left out,
and a root without a usable bus range is left out. The other roots are not
touched, and each fault logs one line with the path of the root
([docs/pci-bar-assignment-design.md](../../docs/pci-bar-assignment-design.md)).

On an ACPI host, deviced keeps every address that firmware set, and gives one to
the BARs that have none that works. After the scan, `PciFirmwareSetupRecord`
compares every BAR with the windows of the host and of the bridges above it, and
with everything recorded before it. A BAR that reads 0, does not fit or overlaps
something logs one line with the reason. `PciAssignHostBars` then places these
BARs, bus by bus and the largest first. A placed BAR logs its new and its old address.

A bridge passes on what lies in one of its windows. A window that firmware opened is
never changed. When a missing memory BAR stands behind a closed one, the window is opened
at the lowest free place, just large enough for everything behind it that needs an
address, and one line names its range. A prefetchable BAR tries the open window of a bridge
first and gets the other one opened when that has no room. A closed window above one that
firmware left open stays closed, and the BARs behind are refused. I/O windows stay closed. When all BARs are placed
or refused, each bridge with a working BAR behind it gets the forwarding and the bus
mastering that it lacks. The functions behind lose their own bus mastering before that,
so that a device that firmware left running can't write to memory. Its driver turns it on
again. When one of them keeps it, the bridge goes without bus mastering. Memory or I/O
forwarding stays off with a warning when a BAR of the bridge itself has no address, or when
something else answers in its window. A window that does not take its range is closed again and
not used. The host stops only when that fails as well.

A BAR that finds no place is refused: the memory or I/O decoding of its function goes
off and stays off, with one error line. When a bridge, the screen or a disk on the
fixed IDE ports needs that decoding, the BAR stays as it is with a warning. No driver
gets it in either case. The same happens when the kernel refuses a new address at
publication. When the decoding of a function can't be turned off, only that function is
lost and not the host.

Nothing is placed or refused on a host that lost a window to a fault or has none, and on
no host when the ranges to keep out of are not all known. One line per host counts the
BARs. All of this runs once for each host.

AML runs on its own thread and may access configuration space at any time. So
every group of accesses that changes a register runs in the PCI critical
section (`PciCriticalSectionEnter`): sizing the BARs of a function, writing a
BAR, changing the command register, the bus numbers or the ACS bits. The
section must not be held while deviced waits for the AML thread, as the
interrupt routes of the scan do.

`dependency/` holds what a device needs before its driver can use it, and the
code that switches it. Every bus uses this folder, because all of them read
the same device tree. `owners.h` has the locking rule of the folder: no
request to a driver and no wait happens with the dependency lock or a bus
lock held, and each controller and each regulator has an operation lock
instead. `consumer/consumer.h` has the rule for the record of one device: a
request marks its device busy and runs without the lock of its bus.

| Files | What they hold |
|---|---|
| `owners.c` | The owners that have registered for a node and a kind of dependency, for the whole machine, and the dependency lock. One node can have an owner for each kind, for example a clock owner and a reset owner. `owners.h` declares this list and the operations an owner provides. |
| `owners/regulator.c` | The supply owners of `regulator-fixed` and `regulator-gpio` nodes. They change the hardware through the internal GPIO line interface. |
| `consumer/consumer.h` | The record of one device's dependencies. A bus keeps one inside its own record of the device. |
| `consumer/plan.c` | The dependencies of a device, decoded once. |
| `consumer/prepare.c` | `DevicePrepare`, `DeviceStart` and `DeviceStop`: acquiring and releasing the dependencies. `DmConsumerPreparationEnd` ends a preparation when the device leaves the registry or its driver has ended. |
| `consumer/waiting.c` | Decides whether a device must wait because a dependency has no owner, marks it, and releases it with a binding job when the owners arrive. It also notifies other registered buses after a controller enable. The ACPI device bus marks and releases its own devices (`bus/acpi/connections.c`). |
| `consumer/clock.c`, `consumer/supply.c` | What a driver asks about the clocks and supplies of its own device. |
| `consumer/requests.c` | `DmConsumerRequest`: the one handler for the requests of a driver that are answered from the consumer record: the ones that reach its device's dependencies (stage, device reset, clock, supply, controller, GPIO line and connections requests), and the description of its firmware node. `DmConsumerDriverLost`: the cleanup after a driver whose process ended. The platform bus and the RP1 bus both call them, each with its own rules. |
| `consumer/gpio-line.c` | The GPIO line request of a driver: set or read a line that the device's own node or a node below it names. See "GPIO lines of a driver" in docs/device-controllers.md. |
| `consumer/connections.c` | The connections request of a driver: which I2C controller the device's own node names in `ddc`, and the device and driver that serve it. See "I2C controllers" in docs/device-controllers.md. |
| `controller/controller.c` | A device that works as a GPIO, clock, pin, reset, power domain or I2C controller for others. `record.h` is its record, for this folder only. `DmControllerInUse` reports whether a controller still has active users. |
| `controller/clock-owner.c`, `controller/gpio.c`, `controller/pins-owner.c`, `controller/reset-owner.c` | The clock owner, the GPIO lines and the GPIO line owner, the pin-state owner and the reset owner that such a controller offers inside deviced. They change the hardware through the controller's driver. The GPIO line owner changes none: it keeps a device that names lines of the controller a user of it. |
| `controller/i2c-owner.c` | The I2C owner of a controller from the device tree. It changes no hardware and sends no request: it keeps a device that uses the I2C controller a user of it. An HDMI node names its controller in `ddc`. |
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
| `lifecycle/waiting.c` | Passes the devices of the bus to `DmConsumerWaitingRelease` after an owner registered, and logs the waiting devices that a known driver matches. |
| `requests/device.c` | The requests for one device. It takes the bus lock, answers what only the bus knows, and passes every request that reaches the device's dependencies or reads its firmware node to `DmConsumerRequest`. |
| `requests/prepare.c` | The rules the bus gives `DmConsumerRequest` and `DmConsumerDriverLost`: the DMA and interrupt users that must be gone before a stop, the controller kinds it allows, the release of its waiting devices, and the release of the interrupt leases of an ended driver. |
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
| `child.c`, `child-resources.c` | The requests for one child. Its resources and interrupt requests are answered here. Every other request goes to `DmConsumerRequest`, with the rules of the RP1 bus. |
| `waiting.c` | Passes the children of the bus to `DmConsumerWaitingRelease` after an owner registered, so a child gets its driver once every dependency of its plan has an owner. Every child has the plan of its own node. A child that names a clock, pin state or GPIO line of the clock block or the GPIO block waits for them, which the driver `modules/platform/rp1` serves as clock, GPIO and pin controllers: on the bundled trees the UARTs, the Ethernet MAC, `usb@200000` (its VBUS pin state), `adc@c8000` and `dma@188000`. |
| `runtime.c`, `runtime-pci.c`, `runtime-source.c` | Starts and stops the chip, its MSI-X messages and the interrupt source of each child. |
| `interrupt.c`, `completion.c` | The interrupt controller inside the RP1, and the acknowledge that ends a level interrupt of a child. |
| `dma.c` | DMA address rules. |

`bus/legacy/fixed.c` adds the PS/2 controller of a PC, which no bus reports.
It is a startup step of its own.

`bus/legacy/framebuffer.c` adds the framebuffer that the firmware set up, which
no bus reports either. It is the last startup step, and asks the kernel once
(`BootVideoQuery`). When there is a framebuffer it registers one device with the
vendor `0xFFEF` and the product `0x0040`. The driver `modules/graphics/fb-display`
binds to it and shows images of the display contract. A machine without a
framebuffer, or one in the text mode of a PC, gets no device. Raspberry Pi builds do
not have the step, as `modules/graphics/bcm-display` takes the display from the
firmware there.

## The ACPI node of a PCI function

Firmware can describe a PCI function in the ACPI tables too. The device there has
an `_ADR` with the device and function number, and it sits below the device of the
bus that the function is on. This is the ACPI node of the function. It holds
methods of the function and the devices behind it. An I2C controller is an example:
its node has the bus timing, and the touchpad is a child of the node.

deviced looks for the node when it publishes the function (`PciAcpiNodeFind`), and
only when the function can get a driver. A node that `_STA` hides does not count.
Two usable nodes for one function are a firmware fault. The function then works
without a node, with one warning. A function without a node logs nothing.

The driver of the function never names a path. deviced takes the node of the
driver's own function for these requests:

- `DeviceControllerEnable` with `DEVICE_CONTROLLER_I2C` makes the function the
  controller for the path of its node. The devices of the ACPI device bus that wait
  for that path are then given to their drivers, as behind a controller of that bus.
  The rules are the same too: the function must be prepared first, and `DeviceStop`
  is refused until the driver has disabled the controller. GPIO is refused. The
  interrupt pins of a GPIO controller are found through the `_CRS` of its ACPI
  device, and deviced reads no `_CRS` for the node of a PCI function.
- `DeviceAcpiEvaluate` runs one object directly below the node. The limits are those
  of an ACPI device: no reserved name except `_DSM`, the same sizes, and one
  evaluation at a time for each function.

When the driver ends, the controller ends with it (`__PciDriverLost`), and the node
stays for the next driver. When the host is removed, the controllers end after the
registry has let go of the functions, and then the nodes are freed. At a shutdown such
a driver is stopped late, like every controller.

PCI functions are published before the ACPI devices, so a PCI driver can enable a
controller while the ACPI device bus is still starting. A device that already waits is
not released at that moment, as its DMA route is not registered yet. The bus releases
it once it has enabled binding (`AcpiBusBindingIsEnabled`). A device that waits for another
controller as well gets one debug line then, `acpi: <path> still waits for gpio <controller>`.

`testing/firmware/pci-acpi-node-test.sh` tests what the driver can do with the node. The
search in the namespace is in `testing/acpi/test_pci.py`, and the start order in
`testing/acpi/acpi_bus_test.py`. `testing/virtio_boot.py --pci-acpi-node` boots a driver
that uses its node (BUILDING.md, "The ACPI node of a PCI function on QEMU").

## Switching a PCI function on

A PCI function can be handed over switched off. In the power state D3 it answers
configuration reads and nothing else. Some PCs leave their I2C controllers like that. deviced
brings such a function to D0, the state in which it works, before a driver is told about it
(`PciPowerOn`). `__PublishPciDevice` asks for it before the registry knows the function, and
only when the manifest of a driver matches. A function that no driver takes stays as it is.

The order is that of Linux (`pci_power_up`):

1. Read the power state. In D0 nothing more happens, and nothing is logged. A function
   without a power management capability is left alone.
2. Run `_PS0` of the function's ACPI node, if there is one. `_PS3` and the other power methods
   of a device never run. A driver can't ask for any of them, as its evaluate request refuses
   the names.
3. Read the state again. When it is still not D0, write 0 to the power register and wait
   10 ms.
4. Write every BAR again from deviced's record, each with decoding off, and read it back. A
   chip may lose its BARs on the way from D3 to D0, and a firmware method may clear them.

One debug line then says what was done. A function that does not reach D0, or whose BAR does
not take its address, is published without a driver, with an error line. When the old
registers can't be put back after such a BAR, the whole host stops, as for a new address. The
PCI critical section is held for each access, and never while `_PS0` runs or the 10 ms pass.
deviced never switches a function off.

`testing/firmware/pci-power-test.sh` tests the step on the host. BUILDING.md, "PCI functions
that are switched off on QEMU", has the boots.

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
- One more exception belongs to the PCI host bridges of the BCM2712 (Raspberry
  Pi 5 and Compute Module 5): two small register blocks outside the bridge
  that only these bridges use. `bcm_reset` (`brcm,brcmstb-reset`) holds the
  reset line of each bridge, and `pcie_rescal`
  (`brcm,bcm7216-pcie-sata-rescal`) starts the calibration of their PHY.
  `bus/pci/hosts/broadcom` maps and writes both (`__Bcm2712BridgeReset`,
  `BcmPciRescal`). They stay in deviced for three reasons:
  - The RP1 sits behind one of these bridges, with the serial port and the
    clocks of half the board. A driver process for the two blocks would have
    to run before the bridge can start, and a board whose driver did not
    start would have no serial port to say so.
  - The bring-up needs the order bridge released, calibration, bridge reset
    again, and a bridge must be left released when it stops. The reset
    contract (`protocols/contracts/reset.gr`) asserts a line with its last
    user and has no call that runs a calibration and waits for it.
  - The stop of a bridge runs inside the PCI critical section, where no
    request to a driver may be sent.
  The BCM2711 of the Raspberry Pi 4 needs no such exception: both of its
  resets are bits in the register block of the bridge itself.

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

## Lock order

Several jobs of deviced hold more than one lock at a time. They all take the
locks in this order:

1. The DMA lock (`g_dmDmaLock` in `core/dma.c`).
2. The PCI critical section (`PciCriticalSectionEnter`).
3. The waiting lock (`g_waitingLock` in `dependency/consumer/waiting.c`), the
   list of buses that are told when a controller is enabled. A job holds it
   while it calls each of these buses.
4. The lock of one bus, such as the RP1 bus or the platform bus.
5. The dependency lock (`dependency/owners.h`).
6. The device registry lock (`g_dmDevicesLock` in `core/devices.c`).

The lock of the driver list (`g_driversLock` in `core/drivers.c`) comes before all
of them. A job may skip locks, but never goes back up the list.

The registry lock comes last, so a bus may ask the registry about a device with
its own lock held. The removal of the RP1 runtime does that to learn whether a
child still has DMA in use (`DmDeviceDmaInUse`). The registry never calls a bus
with its lock held.

The DMA lock comes before the bus locks because the DMA service holds it
while it asks a bus to describe, prepare or stop DMA, and the bus then takes its
own lock. If another job held the PCI critical section and waited for the DMA
lock, both jobs would wait forever. So the start of the RP1 takes the DMA lock
before the critical section (`__PciPrepareAttachment` in `bus/pci/publish.c`).

`dependency/owners.h` has the rules for the operation locks of controllers and
regulators, and for the lock of an ACPI device.

## Words

Host. The bridge between the CPU and a tree of PCI buses. A function is one
PCI device behind it.

Child. A device inside the RP1.

Publication. Handing device records to the registry. Devices are published in
groups, and no driver is bound until the whole group is registered.

Dependency. Something a device needs before its driver can use it: a clock, a
supply, a reset line, the controller of a GPIO line that its driver
sets, or an I2C controller. `dependency/owners.h` defines this word and the five after it.

Owner. The code that switches the dependencies of one device tree node.

Consumer. A device that needs dependencies. `dependency/consumer/consumer.h`
is its record.

Token. What an owner hands out for one device's use of one dependency.

Users. The tokens of an owner that have not been given back, and the
reservations of acquires that still run.

Operation lock. The lock that one controller record or one regulator holds
across one operation, the requests to the driver and the waits included. Only
operations on the same controller or the same regulator wait for each other. See
`dependency/controller/record.h`.

Prepared. A device whose dependencies are all acquired. `DevicePrepare` does
that and `DeviceStop` undoes it.

Waiting. A device that is published but kept from its driver, because one of
its dependencies has no owner yet. `Binding` in `struct DmDependencyConsumer`
says whether a device waits, on the platform bus, the RP1 bus and the ACPI
device bus. See `dependency/consumer/consumer.h`.

Busy. A device of the platform bus or the RP1 bus whose driver has a request
running. The request marks the device busy and runs without the lock of the
bus, so a slow request holds up no other device. A second request for a busy
device waits until it is idle again. See `dependency/consumer/consumer.h`.

Driver ended. A device whose driver process has ended while deviced undoes
what the driver left behind (`DmDeviceDriverEnded` in
`core/device-private.h`). New requests, DMA binds and driver lookups are
turned away until the device is unbound. See "When a driver ends".

Controller. A device whose driver switches GPIO lines or clocks for other
devices, or serves an I2C bus. See [docs/device-controllers.md](../../docs/device-controllers.md).

Firmware. In this service the word means the description of the hardware that
firmware leaves behind, which is the device tree or the ACPI tables. The driver
for the VideoCore firmware of a Raspberry Pi is a different thing and lives in
`modules/platform/rpi-firmware`.

Clocks and supplies each have two files. The folder says which is which.
`dependency/consumer/clock.c` and `dependency/consumer/supply.c` answer a
driver that asks about the clocks and supplies of its own device.
`dependency/controller/clock-owner.c` and `dependency/owners/regulator.c`
are owners, and they change the hardware.

Three owners change no hardware. The GPIO line owner
(`dependency/controller/gpio.c`) and the I2C owner
(`dependency/controller/i2c-owner.c`) only count the devices that use a
controller. `bus/platform/owners/pins.c` is the third. Vali has no driver
for the BCM2712 pin controllers, so it accepts only the pin states that may
stay as the boot firmware set them: the pulls of the eMMC pads. See
[docs/bcm2712-gpio-and-pins.md](../../docs/bcm2712-gpio-and-pins.md).

## Who counts DMA users

The registry has the only count of the DMA leases on a device (`DmaLeases` in
`core/device-private.h`). A bus keeps no count of its own. It asks
`DmDeviceDmaInUse` before a stop releases the clocks and supplies of a device.

The count goes up before the bus is asked for DMA (`PrepareDma`), and down again
when the bus refuses. This order matters when a driver asks for DMA and stops its
device at the same time:

- The bus grants DMA only while no request of the device runs. The lease is
  counted by then, so a stop that starts later sees it and answers `OS_EBUSY`.
- When the stop has marked the device busy first, the bus refuses the DMA and the
  lease is given back. If the stop looks at the count in between, it answers
  `OS_EBUSY` as well, before it has changed anything. The driver can send the
  stop again.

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
   `include/device-bus.h`), the clients of deviced are told that the device is
   gone (`device_update`, see below), and the driver of the device is cleared.
   Each device logs one notice line when it is unbound. The platform bus and the
   RP1 bus share that cleanup (`DmConsumerDriverLost` in
   `dependency/consumer/requests.c`): the controller of the device ends, then
   its interrupts are released, then its clocks, supplies and other
   dependencies.

A device that another process registered can have transfers and mappings of the
ended driver left on its bus, which deviced knows nothing about. So that process,
and nobody else, gets the event `driver_ended`. usbd then detaches the device from its
USB controller and removes it (`services/usbd/docs/flows.md`). The event is the last
step of `DmDeviceDriverLost`, with no lock held. It is also sent when a request of the
driver never returned. It is not sent for a device that is being removed, for one that
was only queued for the driver, during a system shutdown, or when the driver registered
the device itself, as the PS/2 driver does with its ports. gracht sends an event only to
a client that is registered with the server, so the handler of `register` registers the
caller and the record keeps the connection (`RegistrantClient`).

The device stays registered without a driver. Nothing binds a driver to it
again: the driver refresh runs only at startup. When a request of the ended
driver never returns inside deviced (30 seconds), its bus callback may still
run, so nothing is undone: the device stays in the driver ended state with its
driver, and keeps turning requests, binds and driver lookups away. Only its
removal ends that.

`device_update` with `connected` false means that clients can no longer use the
device and that its DMA has ended. A client such as netd then frees the memory it
shared with the driver, so deviced sends the event only with proof. What it can
prove depends on the bus:

| Device | DMA after a driver that ended with DMA open | Event |
| --- | --- | --- |
| PCI function | Bus mastering is turned off and read back, with or without an IOMMU. Then the lease is released. | Sent |
| Platform or ACPI device, such as the Ethernet block of the Raspberry Pi 4 | The bus cannot stop it. The lease is kept. | Not sent |
| Child of the RP1, such as the Ethernet block of the Raspberry Pi 5 and the CM5 | The RP1 function cannot be stopped. The lease is kept. | Not sent |
| USB device, such as a USB Ethernet adapter | The device has no lease. Its USB controller does the DMA and goes on with it. usbd ends it and then removes the device (`driver_ended`, see below). | Sent by the removal |

A device whose driver released its DMA before it ended, or never used DMA,
holds no lease. It gets the event on every bus but USB.

When nothing proves that DMA has ended, the record keeps that the clients still have to
be told (`enum DmClientNotice`). The list of protocols goes with the driver. The later
removal of the device sends the event with the proof of the bus.

The event is sent once for each device, and only for a device whose driver had
announced a protocol, as no client knows another one. It is sent under the
registry lock, as `protocol_device` is, while the device still refuses drivers,
so the announcement of a later driver cannot arrive before it. A lease that is
released after the cleanup has waited 30 seconds for it is not announced any
more.

The removal of a device sends the event as well, also for a USB device, when its
bus has ended the DMA (see "When a device is removed"). `DmDeviceDestroy` does not
send it.

A driver that ends with DMA open makes the kernel close every binding of its
recovery group and ask deviced to stop the group. A PCI function is a
recovery group of its own, so no other function of the PCI host loses its
DMA. Behind an IOMMU there is one exception: functions of one PCI device that
ACS does not separate can send requests to each other without passing the
IOMMU, so they share one DMA domain and are one recovery group (a function
group, `PciDeviceGetFunctionGroup`). The PCI bus stops a group by turning bus
mastering off on every member (`__PciStopDma`). The stop completes, the kernel
cleans the group, and the lease and what it guards are released. The functions
then refuse every later DMA bind with `OS_ECANCELLED`, as a stopped host does,
until they are removed: a function may still hold the ring and buffer
addresses of the driver that ended, and with its bus mastering on again it
could write into memory that now belongs to someone else before a new driver
has reset it. Nothing resets a function today.

The children of the RP1 share its PCI function, and so its requester ID, and
are one recovery group named by that function. Turning its bus mastering off
would stop every child, and nothing would turn it on again, so that group
cannot be stopped. Its lease is kept with a warning, but only the RP1
children are blocked. A platform or ACPI device with a direct route is a group
of its own. It cannot be stopped either, so it keeps its lease and refuses later
binds, but the other devices of its bus keep their DMA. The platform devices
behind an IOMMU stay together in one group named by the bus, because they may
share a stream.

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
returned, or by the removal of the device, which waits for the same requests.

A process that ends without reporting its exit to processd sends no event,
and its devices keep the driver (`child_exited` in `protocols/process.gr`).

## When a device is removed

A process can remove a device that it has registered (`sys_device.unregister`).
usbd does that when a USB device was pulled. deviced runs these steps
(`DmDeviceUnregister` in `core/removal.c`):

1. It checks the request. The caller must be the process that registered the
   device. The kernel supplies its identity with the message, and the record of
   the device keeps the one of `register`. A device that deviced published itself
   has none, so no process can remove it. A device with child devices is refused,
   and so is every removal during a system shutdown. A refusal changes nothing.
2. The device becomes `DmDeviceRemoving`. New requests, DMA binds and driver
   lookups are turned away, and a second removal answers `OS_EBUSY`.
3. It asks the driver to let the device go (`remove_device` in
   `protocols/contracts/driver.gr`) and waits at most 10 seconds. No lock is held.
   The driver learns whether the bus has stopped the DMA of the device. A device
   without a driver skips this step, and so does one whose driver process has ended
   (`DmDriverHasEnded`). The exit job may not have reached such a device yet.
4. It clears the driver with steps 2 to 6 of `DmDeviceDriverLost`. The clients get
   `device_update` when the caller passed `DEVICE_UNREGISTER_FLAG_DMA_ENDED`, no DMA
   lease is left and the driver had announced a protocol. Without the flag nobody is
   told (`enum DmDmaProof` in `core/device-private.h`). When the driver ended earlier and
   the clients were not told then, they are told now, under the same conditions.
5. `DmDeviceDestroy` frees the record. One debug line names the driver's answer
   and the number of devices that are left.

The driver cannot refuse, as its device is gone. deviced drops the record after
every answer and passes the answer on to the caller. The clients are told after
every answer too, because the proof comes from the bus and not from the driver. So
the process of the driver may still run when a client gets the event. The record
stays in one case. A request of the driver that runs inside deviced still uses the
record. If it does not return in 30 seconds, deviced logs an error and the device
stays in `DmDeviceRemoving` for good.

`register_device` has no answer, so the removal must not overtake it.
`DmDriverBeginRemoval` takes the lock of the driver list, under which every
`register_device` is sent.

The ID of a removed device is never given to another one while deviced runs, as
clients keep IDs. deviced counts them up in 32 bits. After the last one it refuses to
add a device (`OS_EOVERFLOW`).

Only one cleanup runs at a time. When the driver process ends during step 3, the
job of that exit leaves the device alone, and the removal takes the end of the
process as `OS_EOK`. It still waits out the 10 seconds, as nothing ends the wait
early. When the exit job was there first, the removal waits until that job is done
before it takes a request count of its own. Each of the two would otherwise wait
for the count of the other.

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
`bus/platform/lifecycle/startup.c`, `LegacyEnumerate` in
`bus/legacy/fixed.c` and `BootFramebufferEnumerate` in
`bus/legacy/framebuffer.c`.

## Further reading

- [docs/device-controllers.md](../../docs/device-controllers.md): controller drivers.
- [docs/device-supplies.md](../../docs/device-supplies.md): supplies and regulators.
- [docs/rp1.md](../../docs/rp1.md): the RP1.
- [docs/rp1-controllers-design.md](../../docs/rp1-controllers-design.md): a proposal to serve the RP1 clocks, GPIO lines and pin states through owners.
- [docs/bcm2712-pcie.md](../../docs/bcm2712-pcie.md): the PCI host of the Raspberry Pi 5.
- [modules/platform/rpi-firmware/README.md](../../modules/platform/rpi-firmware/README.md): the firmware driver that deviced uses as a GPIO and clock controller.
- [modules/platform/brcm-soc/README.md](../../modules/platform/brcm-soc/README.md): the driver for the blocks of the BCM2711 and BCM2712. It serves the GPIO blocks of the BCM2712, the reset lines and clock gates of the HDMI dvp blocks, and the V3D power domain and reset of the pm block of the BCM2711.
- [docs/bcm2712-gpio-and-pins.md](../../docs/bcm2712-gpio-and-pins.md): the eMMC host of a Compute Module 5, its GPIO line and its pin states.
