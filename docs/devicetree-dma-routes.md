# Device Tree DMA routes for platform devices

This page describes how Vali works out which RAM a Device Tree platform device
can reach with direct DMA, and at which device address. It covers the rule for a
bus that has no `dma-ranges` property, and the one board rule that exists today:
the BCM2712 peripheral bus, where the VideoCore mailbox and SDIO1 sit.

The code lives in two places. `librt/libfdt` holds the shared decoder
(`FdtDmaDecode`, `FdtDmaCompose`) and the board rules (`FdtDmaBoardRoute`). The
kernel's device pool scan (`kernel/arch/aarch64/devicetree/device-pool-fdt.c`)
and deviced's `FdtPlatformDma` (`services/deviced/firmware/bindings/dma.c`) both
use it.

## How a route is built

`FdtPlatformDma` starts from the enabled `memory` nodes, as CPU physical
addresses. It then walks the device's parent buses from the root down to the
device's own bus. At each bus it applies that bus's `dma-ranges`:

| `dma-ranges` on the bus | Meaning |
| --- | --- |
| Present with windows | Each window maps child bus addresses to parent addresses. RAM outside every window is dropped. |
| Present and empty (`dma-ranges;`) | Addresses pass through unchanged, limited by the bus's `#address-cells`. |
| Missing | The bus gives no DMA route. The device gets `OS_ENOTSUPPORTED`. |

The result is a list of `{PhysicalBase, DeviceBase, Length}` ranges. Drivers
allocate DMA memory inside it and hand `DeviceBase` addresses to the hardware.

A missing property is detected before the bus's cell counts are checked. There
is nothing to decode, so a bus such as `/clocks` on BCM2712 (a `simple-bus` with
`#size-cells = <0>` that holds fixed clocks) reads as "no route" and not as an
unsupported cell format.

## Why a missing `dma-ranges` means no route

The Devicetree specification says, for `ranges`, that a bus without the
property has no mapping between its children and its parent's address space.
Its `dma-ranges` section gives the value types and says nothing more about an
absent property. Vali reads `dma-ranges` the same way as `ranges`.

Linux is stricter in its lookup and looser in what follows. `of_dma_get_range`
in `drivers/of/address.c` walks up from the device's bus looking for a
non-empty `dma-ranges`. An empty property sends it one level further up. It
returns `-ENODEV` when it reaches the top without a non-empty one, or when a
node above the device's own bus has no property at all. Then
`of_dma_configure_id` in
`drivers/of/device.c` decides. For platform devices it is called with
`force_dma` set, and on `-ENODEV` it keeps going without a DMA map. The device
gets 1:1 bus addresses and the 32-bit mask that `of_platform_device_create_pdata`
gave it. That fallback is there for old trees. It is a guess.

Vali does not copy the guess for every bus. On BCM2711 (Raspberry Pi 4) the
devices on `/soc` see the first 1 GiB of RAM at bus address `0xc0000000`. The
tree says so with `dma-ranges = <0xc0000000 0x0 0x00000000 0x40000000 ...>`.
If a tree like that lost its `dma-ranges`, a 1:1 guess would hand devices wrong
addresses and nothing would report it. A refused route shows up at once, in the
log line `__PlatformDmaApplyBuses: node N has no DMA route through parent M`.
The kernel has a second reason. It places one shared device pool at boot, in RAM
that every active DMA route can reach. A route that is only a guess would move
that pool.

## Board rules

When a bus has no `dma-ranges`, both walkers ask `FdtDmaBoardRoute` for a board
rule. They only ask for a three-level path: the root, one bus directly below it,
and the device directly below that bus. Every node on the path must also pass
the direct DMA checks (`FdtDmaDeviceIsDirect`, `FdtDmaBusIsDirect`). Disabled
nodes, PCI nodes, `iommus`, `iommu-map`, `dma-parent` and `memory-region` all
stop the walk first. An explicit `dma-ranges` in the tree always wins over a
board rule, even an empty or malformed one.

A board rule is written per SoC, from what the hardware and the reference
kernels show. Each rule gets host tests and mutation checks in `testing/`.

### BCM2712 peripheral bus

`FdtDmaBcm2712Soc` in `librt/libfdt/bcm2712.c` covers the peripheral bus of the
BCM2712, the SoC of the Raspberry Pi 5, the Compute Module 5 and other boards.
The tree describes it as:

```
soc@107c000000 {
    compatible = "simple-bus";
    #address-cells = <1>;
    #size-cells = <1>;
    ranges = <0x00000000 0x10 0x00000000 0x80000000>;
};
```

It has no `dma-ranges`. That holds for the mainline Linux `bcm2712.dtsi`, for
the Raspberry Pi kernel tree (branch `rpi-6.12.y`) and for the DTBs bundled in
`boot/rpi/firmware`. The VideoCore mailbox (`mailbox@7c013880`,
`brcm,bcm2835-mbox`) and SDIO1 (`mmc@fff000`, the Pi 5 card slot and the CM5
eMMC) both sit on this bus.

The rule matches when:

- the root compatible contains `brcm,bcm2712` (the board name is not checked),
- the bus is a `simple-bus` with one address cell and one size cell,
- the device's first register block, as a CPU address, lies fully inside the
  bus window `0x10_0000_0000-0x10_7fff_ffff`.

On a match the bus passes CPU physical addresses through unchanged. Most
devices get RAM below 4 GiB. The VideoCore mailbox (`brcm,bcm2835-mbox`) gets
only the first 1 GiB, up to `0x3fffffff`. The device compatible only selects
that limit. `FdtPlatformDma` then cuts the route down to the RAM that exists.
The kernel pool scan does the same, and the device pool has to suit every
route, so on BCM2712 boards it lands below 1 GiB. SDIO1 can still use
buffers anywhere below 4 GiB without bouncing them.

The basis for 4 GiB on the bus: Linux gives every device on it a 32-bit DMA
mask and no DMA map, as described above, and its SDIO1 driver works on that.

The basis for 1:1 addresses below 1 GiB for the mailbox:

- `rpi_firmware_property_list` in `drivers/firmware/raspberrypi.c` allocates
  the message buffer with `dma_alloc_coherent` on the mailbox device and passes
  the returned bus address straight to the mailbox. There is no alias and no
  mask, apart from the low 4 bits that carry the channel number (8 for
  property calls). On the current Raspberry Pi tree (`rpi-6.12.y`) `/soc` has
  no `dma-ranges`, so that bus address is the CPU physical address.
- The same tree keeps the `linux,cma` pool, which backs every
  `dma_alloc_coherent` buffer, inside the first 1 GiB with
  `alloc-ranges = <0x0 0x0 0x0 0x40000000>`. So Linux never hands the
  VideoCore a buffer above 1 GiB.
- The older tree (`rpi-6.6.y`) said the same thing on the bus itself, with the
  comment "Emulate a contiguous 30-bit address range for DMA" and
  `dma-ranges = <0xc0000000 0x0 0x0 0x40000000>` on `/soc`: the BCM2711
  layout, where the VideoCore reads bits 31:30 as a cache alias and the low
  30 bits as the address.
- The bundled CM5 tree leaves `0x3fc00000-0x3fffffff` out of its RAM. That is
  where a buffer at, for example, `0xffc00000` ends up once bits 31:30 are
  read as an alias. A CM5 run that gave the mailbox a 4 GiB route put the
  message page high: the mailbox answered, but the reply never reached the
  page.

A first version of the rule gave the whole bus 1 GiB. That worked for the
mailbox, but SD buffers above 1 GiB then went through bounce buffers for no
reason, so the cap now applies to the mailbox alone.

The `rpi-firmware` module opens its DMA context with a limit of `0xFFFFFFFF`
and hands the device address of its message page to the mailbox. With this rule
the mailbox gets one or more ranges where `DeviceBase == PhysicalBase`, all
below 1 GiB. On BCM2711 the same module gets `DeviceBase == 0xc0000000 +
PhysicalBase` from the tree's `dma-ranges`, which reaches the same first 1 GiB
of RAM. The message page lives in the device pool, which the kernel maps as
uncached RAM. The mailbox code only needs a store barrier before it writes
the mailbox register and a load barrier after the answer word. deviced logs
the ranges when the driver opens DMA, in lines like
`Platform: device N (node M) DMA range 1 of 1: device 0x...-0x... is CPU 0x...`.

Once the message page is reachable, BCM2712 firmware still refuses some
tags. It no longer has get board model or get board revision, and answers
them with buffer code 0x80000001 ("could not parse the request"). Raspberry
Pi points to the device tree for that information. The module only needs
the firmware revision to know the transport works, so it skips refused board
tags (see its README).

## Tests

- `testing/firmware/bcm2712_dma_test.inc`, run by
  `testing/firmware/shared-tree-test.sh` against the bundled Pi 4, Pi 5 and
  CM5 DTBs. It checks the SDIO1 and mailbox routes on BCM2712, the bus window
  edges, the `/clocks` refusal, and that the Pi 4 mailbox still gets the
  `0xc0000000` alias from its tree. `--mutation-check` breaks each condition
  of the rule in turn and expects a failing check.
- `testing/firmware/dma_test.c` checks that a missing property reads as "no
  route" whatever the cell counts are, with nothing logged.
- `testing/arm64-kernel/test_device_pool.py` checks where the kernel puts the
  device pool for trees with only the mailbox on the peripheral bus, with a
  register block outside or across the end of the window, and for the bundled
  Pi 4, Pi 5 and CM5 DTBs.
