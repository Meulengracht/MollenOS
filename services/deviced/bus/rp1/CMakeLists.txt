add_library(deviced-rp1 STATIC
    child-resources.c
    child.c
    clocks.c
    completion.c
    dma.c
    ethernet.c
    interrupt.c
    pins.c
    publish.c
    rp1.c
    runtime-pci.c
    runtime-source.c
    runtime.c
    serial.c
    steps.c
)

target_link_libraries(deviced-rp1 PRIVATE
    deviced-headers
    deviced-core
    deviced-dependency
    deviced-pci
    deviced-firmware
    vali-fdt-headers
    libddk
    libds
    libos-api
    c
)
