# Layer 6 (child of gic, generic only): GICv3 Interrupt Translation Service (ITS).
set(ARM64_ITS_SOURCES
    its.c
    its-commands.c
    its-device.c
)

set(ARM64_ITS_DEPENDS
    vali-arm64-cpu
    vali-arm64-platform
    vali-arm64-memory
    vali-arm64-gic-lpi
)

if (VALI_BUILD_FEATURE_ACPI)
    list(APPEND ARM64_ITS_SOURCES pci.c)
    list(APPEND ARM64_ITS_DEPENDS vali-arm64-iort)
endif ()

add_arm64_module(vali-arm64-its LAYER 6
    SOURCES
        ${ARM64_ITS_SOURCES}
    DEPENDS
        ${ARM64_ITS_DEPENDS}
)
