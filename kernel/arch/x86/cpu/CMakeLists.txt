# Layer 1: CPU features, control registers, port I/O, extended state, and MMIO helpers.
add_x86_module(vali-x86-cpu LAYER 1
    SOURCES
        cpu.c
        io.c
        xstate.c
        cpu-${VALI_X86_WIDTH}.s
        portio-${VALI_X86_WIDTH}.s
)
