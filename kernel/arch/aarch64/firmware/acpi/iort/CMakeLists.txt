# Layer 4 (child of firmware/acpi): IORT parser and lookup catalogue.
add_arm64_module(vali-arm64-iort LAYER 4
    SOURCES
        iort.c
        iort-catalogue.c
        iort-dma.c
        iort-msi.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
)
