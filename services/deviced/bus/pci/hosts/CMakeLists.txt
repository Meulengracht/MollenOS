add_library(deviced-pci-hosts STATIC
    ecam.c
    legacy.c
)

if (VALI_BUILD_FEATURE_RPI)
    target_sources(deviced-pci-hosts PRIVATE
        broadcom/host.c
        broadcom/bcm.c
        broadcom/bcm2711.c
        broadcom/bcm2712.c
    )
else ()
    target_sources(deviced-pci-hosts PRIVATE
        broadcom-stub.c
    )
endif ()

target_link_libraries(deviced-pci-hosts PRIVATE
    deviced-headers
    deviced-firmware
    vali-fdt-headers
    ddk-system
    libds
    libos-api
    c
)
