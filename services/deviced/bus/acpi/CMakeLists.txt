# The ACPI device bus (docs/acpi-device-bus-design.md, stages B1 to B3, and
# the connections of docs/acpi-input-design.md, stage N3). It
# needs the namespace, so bus/CMakeLists.txt only adds this folder in builds
# with ACPI support. The bus never calls ACPICA. The walk and _CRS run on the
# AML thread in firmware/acpi.
add_library(deviced-acpi-bus STATIC
    bus.c
    bus-log.c
    connections.c
    device.c
    interrupts.c
    dma.c
)

target_link_libraries(deviced-acpi-bus PRIVATE
    deviced-headers
    deviced-core
    deviced-dependency
    deviced-acpi
    ddk-system
    libos-api
    c
)
