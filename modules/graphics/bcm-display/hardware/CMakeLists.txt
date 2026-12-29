# Pure-C hardware libraries for BCM2711 (Pi 4) and BCM2712 (Pi 5 / CM5).
# Register reads, writes, clock rate requests, resets and delays all go
# through callbacks so host tests can substitute a register model.

add_library(bcm-display-hardware STATIC
    common/avi.c
    common/limits.c
    common/mode.c
    bcm2711/hvs5.c
    bcm2711/pv2.c
    bcm2711/hdmi5.c
    bcm2711/backend.c
    bcm2712/hvs6.c
    bcm2712/pv0.c
    bcm2712/hdmi6.c
    bcm2712/backend.c
)
target_include_directories(bcm-display-hardware PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)
target_link_libraries(bcm-display-hardware PUBLIC ddk-display ddk-edid)
if (VALI_BUILD)
    target_include_directories(bcm-display-hardware PRIVATE
        ${CMAKE_SOURCE_DIR}/librt/libc/include
    )
endif ()
