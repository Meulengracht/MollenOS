# Layer 7: x86 system timers (CMOS/RTC, PIT, TSC, and Local APIC timer setup).
add_x86_module(vali-x86-timer LAYER 7
    SOURCES
        timers.c
        cmos.c
        rtc.c
        pit.c
        tsc.c
    DEPENDS
        vali-x86-cpu
        vali-x86-apic
)
