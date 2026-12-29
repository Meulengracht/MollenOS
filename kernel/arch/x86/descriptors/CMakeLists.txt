# Layer 4: GDT, IDT, TSS, and interrupt stub table.
add_x86_module(vali-x86-descriptors LAYER 4
    SOURCES
        idt-stubs.c
        gdt-${VALI_X86_WIDTH}.c
        idt-${VALI_X86_WIDTH}.c
        descriptors-${VALI_X86_WIDTH}.s
    DEPENDS
        vali-x86-cpu
        vali-x86-memory
)
