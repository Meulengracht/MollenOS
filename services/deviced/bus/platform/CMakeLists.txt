# One library for the whole bus. The folders split the sources by role:
# lifecycle/  creating, publishing and starting the bus, and collecting its
#             devices.
# requests/   the requests a driver makes about its own device.
# owners/     the regulator owners, the pin state owners and the owners of
#             the V3D power domain and reset on the pm nodes.
# The dependencies of a device and the devices that work as controllers for
# others are handled by the dependency layer (deviced-dependency).
add_library(deviced-platform STATIC
    lifecycle/bus.c
    lifecycle/collect.c
    lifecycle/managed-nodes.c
    lifecycle/startup.c
    lifecycle/waiting.c
    owners/pins.c
    owners/pm.c
    owners/regulator.c
    requests/device.c
    requests/dma.c
    requests/ethernet.c
    requests/interrupts.c
    requests/prepare.c
)

target_link_libraries(deviced-platform PRIVATE
    deviced-headers
    deviced-core
    deviced-dependency
    deviced-firmware
    gracht
    libddk
    libds
    libos-api
    c
)
