# Layer 6 (child of interrupts): legacy 8259 PIC driver.
add_x86_module(vali-x86-pic LAYER 6
    SOURCES
        pic.c
    DEPENDS
        vali-x86-cpu
        vali-x86-interrupt-lock
)
