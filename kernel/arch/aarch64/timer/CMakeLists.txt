# Layer 5: ARM generic physical timer and scheduler tick accounting.
add_arm64_module(vali-arm64-timer LAYER 5
    SOURCES
        timer.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
)
