# The dependency layer, shared by every bus. The folders split the sources by
# role:
# owners.c     the registry of dependency owners and the dependency lock.
# consumer/    what one device needs: its plan, its preparation, and the
#              clock and supply requests of its driver.
# controller/  devices whose drivers switch GPIO lines or clocks for others.
add_library(deviced-dependency STATIC
    owners.c
    consumer/clock.c
    consumer/plan.c
    consumer/prepare.c
    consumer/supply.c
    consumer/waiting.c
    controller/calls.c
    controller/clock-owner.c
    controller/controller.c
    controller/gpio.c
)

target_link_libraries(deviced-dependency PRIVATE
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
add_dependencies(deviced-dependency contract_clients)
