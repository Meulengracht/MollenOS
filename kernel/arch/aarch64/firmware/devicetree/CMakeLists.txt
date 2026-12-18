# Layer 4: Device tree readers (GIC interrupt decoding, platform description,
# serial console discovery, and early DMA device pool route scan).
set(ARM64_DT_SOURCES gic-interrupt.c)
if (VALI_PLATFORM STREQUAL "rpi")
    list(APPEND ARM64_DT_SOURCES
        read.c
        serial-console.c
        device-pool.c
    )
endif ()

add_arm64_module(vali-arm64-devicetree LAYER 4
    SOURCES ${ARM64_DT_SOURCES}
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
)

if (VALI_PLATFORM STREQUAL "rpi")
    target_link_libraries(vali-arm64-devicetree PRIVATE vali-fdt-dma)
endif ()
