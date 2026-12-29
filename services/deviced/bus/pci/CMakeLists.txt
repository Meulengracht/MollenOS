# include subdirectory for pci hosts
add_subdirectory(hosts)

add_library(deviced-pci STATIC
    acpi-node.c
    acpi-query.c
    bar-assignment.c
    bar-placement.c
    bar-resources.c
    bars.c
    bridge-windows.c
    config.c
    device.c
    discovery.c
    discovery-acpi.c
    discovery-dt.c
    discovery-ecam.c
    discovery-legacy.c
    dma.c
    firmware-setup.c
    function-handlers.c
    host-windows.c
    host.c
    interrupts.c
    isolation.c
    kept-out-ranges.c
    msi.c
    msix-device.c
    msix.c
    power.c
    publish.c
    scan.c
    strings.c
)

target_link_libraries(deviced-pci PRIVATE
    deviced-headers
    deviced-core
    deviced-firmware
    deviced-pci-hosts
    ddk-system
    libds
    libos-api
    c
)
