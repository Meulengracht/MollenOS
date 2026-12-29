# Layer 7: CPU exception handling, TSS I/O map fault recovery, and interrupt entry stubs.
add_x86_module(vali-x86-exceptions LAYER 7
    SOURCES
        exceptions.c
        tss.c
        irq-${VALI_X86_WIDTH}.s
    DEPENDS
        vali-x86-cpu
        vali-x86-memory
        vali-x86-descriptors
)
