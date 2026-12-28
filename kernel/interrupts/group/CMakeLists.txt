add_kernel_library(vali-core-interrupts-group ""
    bus.c
    group.c
    reap.c
)

target_include_directories(vali-core-interrupts-group
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(vali-core-interrupts-group PRIVATE
    vali-core-interrupts-bus-handler
    vali-core-interrupts-controller
    vali-core-interrupts-core
    vali-core-interrupts-resources
)
