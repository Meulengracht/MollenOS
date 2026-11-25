# The firmware decoders, in three folders:
# tree/     The parsed device tree itself: nodes, properties, resources,
#           the mapping of the blob and the packed node description.
# bindings/ Decoders of standard device tree bindings, such as dependencies,
#           regulators, GPIO references, PCI hosts and DMA ranges.
# boards/   Decoders that know one vendor's hardware: Broadcom PCI hosts,
#           the RP1 bridge and board-specific DMA rules.
add_library(deviced-firmware STATIC
    tree/fdt.c
    tree/mapping.c
    tree/node.c
    tree/resources.c
    bindings/controllers.c
    bindings/dependencies.c
    bindings/dma.c
    bindings/ethernet.c
    bindings/gic.c
    bindings/gpio.c
    bindings/pci.c
    bindings/platform.c
    bindings/regulators.c
    boards/bcm.c
    boards/board-dma.c
    boards/rp1.c
)

# Only this target consumes vali-fdt's parser source.
target_link_libraries(deviced-firmware PRIVATE
    deviced-headers
    vali-fdt
    vali-fdt-dma
    libddk
    libos-api
    c
)
