# The dependency layer, shared by every bus. The folders split the sources by
# role:
# owners.c     the registry of dependency owners and the dependency lock.
# consumer/    what one device needs: its plan, its preparation, and the
#              clock, supply, GPIO line and connections requests of its
#              driver.
# controller/  devices whose drivers switch GPIO lines, clocks, pin states,
#              reset lines or power domains for others, serve an I2C bus, or
#              pass requests on to the platform firmware.
add_library(deviced-dependency STATIC
    owners.c
    owners/regulator.c
    consumer/clock.c
    consumer/connections.c
    consumer/gpio-line.c
    consumer/plan.c
    consumer/prepare.c
    consumer/requests.c
    consumer/supply.c
    consumer/waiting.c
    controller/calls.c
    controller/clock-owner.c
    controller/controller.c
    controller/firmware.c
    controller/gpio.c
    controller/i2c-owner.c
    controller/pins-owner.c
    controller/power-domain-owner.c
    controller/reset-owner.c
    controller/switch-owner.c
)

target_link_libraries(deviced-dependency PRIVATE
    deviced-headers
    deviced-core
    deviced-firmware
    gracht
    ddk-system
    libds
    libos-api
    c
)

# Requests to GPIO, clock, pin, reset, power domain and firmware drivers use
# the generated contract clients.
add_dependencies(deviced-dependency contract_clients)
