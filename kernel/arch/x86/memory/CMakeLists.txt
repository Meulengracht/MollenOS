# Layer 3: Virtual memory, paging, boot memory map, device mapping, and user copy.
add_x86_module(vali-x86-memory LAYER 3
    SOURCES
        memory.c
        memory-map.c
        device.c
        usercopy.c
        vmem-api-${VALI_X86_WIDTH}.c
        vmem-boot-${VALI_X86_WIDTH}.c
        paging-${VALI_X86_WIDTH}.s
        usercopy-${VALI_X86_WIDTH}.s
    DEPENDS
        vali-x86-cpu
)
