add_kernel_library(vali-core-interrupts-resources ""
    resources.c
)

target_include_directories(vali-core-interrupts-resources
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
)
