# include subdirectory for pci hosts
add_subdirectory(hosts)

add_library(deviced-pci STATIC
    acpi-query.c
    bar-assignment.c
    bar-resources.c
    bars.c
    config.c
    device.c
    discovery.c
    discovery-acpi.c
    discovery-dt.c
    discovery-ecam.c
    discovery-legacy.c
    dma.c
    function-handlers.c
    host-windows.c
    host.c
    interrupts.c
    isolation.c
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
    libddk
    libds
    libos-api
    c
)

# In builds with ACPI support acpi-query.c asks the namespace code
# (firmware/acpi/namespace.h), which includes the ACPICA headers.
if (VALI_BUILD_FEATURE_ACPI)
    target_link_libraries(deviced-pci PRIVATE libacpi-user)
endif ()
