# Layer 7: Kernel entry point and early CPU/board platform initialization.
add_arm64_module(vali-arm64-boot LAYER 7
    SOURCES
        entry.S
        platform-init.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
)
