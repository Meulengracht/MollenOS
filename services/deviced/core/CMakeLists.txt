add_library(deviced-core STATIC
    configparser.c
    drivers.c
    match.c
    initrd.c
    interrupt-leases.c
    io.c
    devices.c
    dma.c
    dma-device.c
    dma-recovery.c
    publication.c
    requests.c
    shutdown.c
)

target_link_libraries(deviced-core PRIVATE
    deviced-headers
    gracht
    libddk
    libds
    libos-api
    c
    libyaml
    vafs
)
add_dependencies(deviced-core service_servers contract_clients)

# In builds with ACPI support shutdown.c asks the namespace code
# (firmware/acpi/namespace.h) to prepare a power-off. That header includes
# the ACPICA headers.
if (VALI_BUILD_FEATURE_ACPI)
    target_link_libraries(deviced-core PRIVATE libacpi-user)
endif ()
