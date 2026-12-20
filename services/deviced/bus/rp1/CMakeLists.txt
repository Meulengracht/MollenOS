add_library(deviced-rp1 STATIC
    child-resources.c
    child.c
    completion.c
    dma.c
    interrupt.c
    publish.c
    rp1.c
    runtime-pci.c
    runtime-source.c
    runtime.c
    serial.c
    waiting.c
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
