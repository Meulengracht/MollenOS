# The hardware backend of the V3D GPU of the Raspberry Pi 4 and 5. It reaches
# the hardware only through DDK calls, so the host harness in testing/graphics
# builds the same sources against a register model. The V3D module links it.
add_library(graphics-v3d-hardware STATIC
    address_space.c
    backend.c
    memory.c
    mmu.c
    overflow.c
    queue.c
    reset.c
    variant.c
)
target_include_directories(graphics-v3d-hardware PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(graphics-v3d-hardware PUBLIC graphics-v3d ddk-graphics-shm)
if(VALI_BUILD)
    target_link_libraries(graphics-v3d-hardware PUBLIC ddk-system)
    target_include_directories(graphics-v3d-hardware PRIVATE
        ${CMAKE_SOURCE_DIR}/librt/libc/include
    )
endif()
