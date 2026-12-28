# Layer 6 (child of interrupts): GICv2 and GICv3 drivers.
# The LPI tables and ITS units exist only in generic builds, which have LPI slots.
add_arm64_module(vali-arm64-gic LAYER 6
    SOURCES
        gicv2.c
        gicv3.c
        gicv3-redistributor.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
)

if (VALI_PLATFORM STREQUAL "generic")
    add_subdirectory(lpi)
    add_subdirectory(its)
    target_link_libraries(vali-arm64-gic PRIVATE vali-arm64-gic-lpi)
endif ()
