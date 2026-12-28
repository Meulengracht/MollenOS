add_kernel_library(vali-core-interrupts-core ""
    dispatch.c
    fast_table.c
    lifecycle.c
    oneshot.c
    select.c
    table.c
)

target_include_directories(vali-core-interrupts-core
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(vali-core-interrupts-core PRIVATE
    vali-core-interrupts-bus-handler
    vali-core-interrupts-controller
    vali-core-interrupts-resources
)
