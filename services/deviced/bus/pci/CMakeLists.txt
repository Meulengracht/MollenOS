# include subdirectory for pci hosts
add_subdirectory(hosts)

add_library(deviced-pci STATIC
    bar-assignment.c
    bar-resources.c
    bars.c
    config.c
    device.c
    dma.c
    function-handlers.c
    host-discovery.c
    host-windows.c
    host.c
    interrupts.c
    msi.c
    msix-device.c
    msix.c
    publish.c
    scan.c
    strings.c
)

target_link_libraries(deviced-pci PRIVATE
    deviced-headers
    deviced-core
    deviced-firmware
    deviced-pci-hosts
    deviced-legacy
    libddk
    libds
    libos-api
    c
)
