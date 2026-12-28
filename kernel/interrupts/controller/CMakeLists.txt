add_kernel_library(vali-core-interrupts-controller ""
    line.c
    message.c
    routing.c
)

target_include_directories(vali-core-interrupts-controller
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
)
