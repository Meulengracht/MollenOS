add_library(graphics-shm STATIC storage.c device_storage.c)
target_link_libraries(graphics-shm PUBLIC graphics-core)
# device_storage.c calls DMACreateStorage.
if(VALI_BUILD)
    target_link_libraries(graphics-shm PUBLIC libddk)
endif()
