# Layer 8: Raspberry Pi device-tree board policy and hooks.
add_subdirectory(interrupts)

add_arm64_module(vali-arm64-board-rpi LAYER 8
    SOURCES
        board.c
        early-serial.c
        device-pool.c
        power.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
        vali-arm64-psci
        vali-arm64-devicetree
)
