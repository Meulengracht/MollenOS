add_library(deviced-legacy STATIC
    fixed.c
)
# The boot framebuffer. The display driver of the Raspberry Pi takes the display from the
# firmware, so its builds must not register the framebuffer.
if (NOT VALI_BUILD_FEATURE_RPI)
    target_sources(deviced-legacy PRIVATE framebuffer.c)
endif ()

target_link_libraries(deviced-legacy PRIVATE
    deviced-headers
    deviced-core
    ddk-system
    libos-api
    c
)
