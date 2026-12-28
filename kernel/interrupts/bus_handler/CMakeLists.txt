add_kernel_library(vali-core-interrupts-bus-handler ""
    bus_handler.c
)

target_include_directories(vali-core-interrupts-bus-handler
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(vali-core-interrupts-bus-handler PRIVATE
    vali-core-interrupts-resources
)
