# Layer 6: Arch interrupt API, dispatch, line table, and GIC child modules.
add_subdirectory(gic)

add_arm64_module(vali-arm64-interrupts LAYER 6
    SOURCES
        interrupts.c
        interrupt-gsiv.c
        line-table.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-timer
        vali-arm64-gic
)
