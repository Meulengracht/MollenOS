# Layer 7: Secondary core startup and SIPI trampoline.
add_custom_command(
    OUTPUT smp_trampoline.c
    COMMAND ${CMAKE_BINARY_DIR}/tools/host/bin/file2c ${VALI_PATH_DEPLOY}/ap.sys ${CMAKE_CURRENT_BINARY_DIR}/smp_trampoline.c __GlbTramplineCode
    DEPENDS file2c ap ${VALI_PATH_DEPLOY}/ap.sys
)

add_x86_module(vali-x86-smp LAYER 7
    SOURCES
        smp.c
        smp_trampoline.c
    DEPENDS
        vali-x86-cpu
        vali-x86-memory
        vali-x86-descriptors
        vali-x86-apic
)
