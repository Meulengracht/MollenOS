# Layer 8: Generic ACPI AArch64 board policy and hooks.
add_arm64_module(vali-arm64-board-generic LAYER 8
    SOURCES
        board.c
        interrupts.c
        power.c
        device-pool.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
        vali-arm64-psci
        vali-arm64-its
)

if (VALI_BUILD_FEATURE_ACPI)
    target_link_libraries(vali-arm64-board-generic PRIVATE
        vali-arm64-acpi
        vali-arm64-iort
    )
endif ()
