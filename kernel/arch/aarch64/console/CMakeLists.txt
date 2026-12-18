# Layer 5: Early polled UART console (PL011 and optional Qualcomm GENI).
set(ARM64_CONSOLE_SOURCES
    output.c
    uart-pl011.c
)

if (VALI_ARM64_GENI_CONSOLE)
    list(APPEND ARM64_CONSOLE_SOURCES uart-geni.c)
endif ()

add_arm64_module(vali-arm64-console LAYER 5
    SOURCES
        ${ARM64_CONSOLE_SOURCES}
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
)

if (VALI_ARM64_GENI_CONSOLE)
    target_compile_definitions(vali-arm64-console PRIVATE VALI_ARM64_GENI_CONSOLE)
endif ()
