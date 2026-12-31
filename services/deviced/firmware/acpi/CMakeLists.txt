# ACPICA in deviced (docs/acpi-device-bus-design.md), the one AML interpreter
# of the system. Only builds with ACPI support build it. tables.c starts the
# table manager, and namespace.c loads the namespace on the AML thread.
add_library(deviced-acpi STATIC
    devices.c
    ec.c
    evaluate.c
    events.c
    namespace.c
    osl.c
    pci-config.c
    pci-dma.c
    pci-motherboard.c
    pci-roots.c
    pci-routing.c
    power.c
    power-ipc.c
    resources.c
    sci.c
    sci-event.c
    sci-registers.c
    sleep.c
    tables.c
)

target_include_directories(deviced-acpi PRIVATE
    ${CMAKE_BINARY_DIR}/protocols
)

add_dependencies(deviced-acpi service_clients)

target_link_libraries(deviced-acpi PRIVATE
    deviced-headers
    gracht
    libacpi-user
    ddk-system
    libos-api
    c
)
