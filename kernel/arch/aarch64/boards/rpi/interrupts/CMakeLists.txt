# Layer 8 (child of boards/rpi): Broadcom SoC interrupt and MSI controllers.
add_arm64_module(vali-arm64-board-rpi-interrupts LAYER 8
    SOURCES
        interrupts.c
        brcm-l2.c
        brcm-l2-firmware.c
        mip.c
        mip-firmware.c
        bcm2711-msi.c
        bcm2711-msi-firmware.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
        vali-arm64-devicetree
        vali-arm64-interrupts
)
