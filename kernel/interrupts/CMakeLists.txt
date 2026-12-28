project (vali-kernel-interrupts)
enable_language (C)

add_subdirectory(resources)
add_subdirectory(controller)
add_subdirectory(bus_handler)
add_subdirectory(core)
add_subdirectory(group)

add_kernel_library (vali-core-interrupts ""
    init.c
)

target_link_libraries(vali-core-interrupts PRIVATE
    vali-core-interrupts-core
    vali-core-interrupts-group
)
