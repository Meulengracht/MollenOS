# Layer 2: Firmware-described platform layout and board hook declarations.
add_arm64_module(vali-arm64-platform LAYER 2
    SOURCES platform.c
    DEPENDS vali-arm64-cpu)
