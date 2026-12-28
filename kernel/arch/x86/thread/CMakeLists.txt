# Layer 7: Architecture thread context creation, switching, and FPU/XSAVE state.
add_x86_module(vali-x86-thread LAYER 7
    SOURCES
        thread.c
        context-${VALI_X86_WIDTH}.c
        thread-${VALI_X86_WIDTH}.s
    DEPENDS
        vali-x86-cpu
        vali-x86-memory
        vali-x86-descriptors
        vali-x86-apic
)
