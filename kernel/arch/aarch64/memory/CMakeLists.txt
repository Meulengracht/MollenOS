# MMU, boot memory validation, device mappings, firmware memory classification
# and early device pool selection.
add_arm64_module(vali-arm64-memory LAYER 3
    SOURCES
        memory.c
        boot-memory.c
        device.c
        device-pool.c
        firmware-memory.c
        usercopy.c
        usercopy.S
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
)
