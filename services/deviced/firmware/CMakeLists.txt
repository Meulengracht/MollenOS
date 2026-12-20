# The firmware decoders, in three folders:
# tree/     The parsed device tree itself: nodes, properties, resources,
#           the shared tree mapped at startup and the packed node
#           description.
# bindings/ Decoders of standard device tree bindings, such as dependencies,
#           regulators, GPIO references, PCI hosts and DMA ranges. No file
#           here includes a header from boards/.
# boards/   Decoders that know one vendor's hardware: Broadcom PCI hosts,
#           BCM2712 pin states and the RP1 bridge. They build on bindings/ and tree/. What a
#           board adds to the PCI decoder is reached through the hooks in
#           bindings/pci.h.
add_library(deviced-firmware STATIC
    tree/decode-log.c
    tree/node.c
    tree/reader.c
    tree/resources.c
    tree/shared-tree.c
    tree/tree.c
    bindings/board-dma.c
    bindings/controllers.c
    bindings/dependencies.c
    bindings/dma.c
    bindings/ethernet.c
    bindings/gic.c
    bindings/gpio.c
    bindings/pci.c
    bindings/pins.c
    bindings/platform.c
    bindings/regulators.c
)

if (VALI_BUILD_FEATURE_RPI)
    target_sources(deviced-firmware PRIVATE
        boards/bcm.c
        boards/bcm2712-pins.c
        boards/rp1.c
    )
else ()
    target_sources(deviced-firmware PRIVATE
        boards/none.c
    )
endif ()

# Only this target consumes vali-fdt's parser source.
target_link_libraries(deviced-firmware PRIVATE
    deviced-headers
    vali-fdt
    vali-fdt-dma
    libddk
    libos-api
    c
)

# ACPICA's table manager, in builds with ACPI support.
if (VALI_BUILD_FEATURE_ACPI)
    add_subdirectory(acpi)
endif ()
