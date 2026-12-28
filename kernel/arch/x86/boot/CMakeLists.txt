# Layer 7: Kernel entry point and early CPU/platform initialization.
add_x86_module(vali-x86-boot LAYER 7
    SOURCES
        platform-init.c
        entry-${VALI_X86_WIDTH}.s
    DEPENDS
        vali-x86-cpu
        vali-x86-descriptors
        vali-x86-smbios
        vali-x86-console
        vali-x86-pic
)
