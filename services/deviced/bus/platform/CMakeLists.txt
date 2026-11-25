add_library(deviced-platform STATIC
    clock.c
    collect.c
    controller.c
    controller-calls.c
    controller-clock.c
    dependency.c
    device.c
    dma.c
    ethernet.c
    gpio.c
    interrupts.c
    managed-nodes.c
    plan.c
    platform.c
    prepare.c
    regulator.c
    startup.c
    supply.c
    waiting.c
)

target_link_libraries(deviced-platform PRIVATE
    deviced-headers
    deviced-core
    deviced-firmware
    gracht
    libddk
    libds
    libos-api
    c
)

# Requests to GPIO and clock controller drivers use the generated contract clients.
add_dependencies(deviced-platform contract_clients)
