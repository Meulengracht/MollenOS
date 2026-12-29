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
    removal.c
    requests.c
    shutdown.c
)

target_link_libraries(deviced-core PRIVATE
    deviced-headers
    gracht
    ddk-system
    libds
    libos-api
    c
    libyaml
    vafs
)
add_dependencies(deviced-core service_servers contract_clients)
