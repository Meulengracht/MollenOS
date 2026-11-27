# One library for the whole bus. The folders split the sources by role:
# lifecycle/  creating, publishing and starting the bus, and collecting its
#             devices.
# requests/   the requests a driver makes about its own device.
# owners/     the registry of dependency owners, the regulator owners and
#             the pin state owners.
# controller/ devices whose drivers switch GPIO lines or clocks for others.
add_library(deviced-platform STATIC
    controller/calls.c
    controller/clock-owner.c
    controller/controller.c
    controller/gpio.c
    lifecycle/bus.c
    lifecycle/collect.c
    lifecycle/managed-nodes.c
    lifecycle/plan.c
    lifecycle/startup.c
    lifecycle/waiting.c
    owners/dependency.c
    owners/pins.c
    owners/regulator.c
    requests/clock.c
    requests/device.c
    requests/dma.c
    requests/ethernet.c
    requests/interrupts.c
    requests/prepare.c
    requests/supply.c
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
