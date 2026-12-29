# SHM and device-storage backend for ddk-graphics-core.

if (NOT COMMAND add_ddk_library)
    if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
        include ("${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
    elseif (DEFINED VALI_ROOT AND EXISTS "${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
        include ("${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
    endif ()
endif ()

add_ddk_library (ddk-graphics-shm
    SOURCES
        storage.c
        device_storage.c
)
target_link_libraries (ddk-graphics-shm PUBLIC ddk-graphics-core)

if (VALI_BUILD)
    # device_storage.c calls DMACreateStorage.
    target_link_libraries (ddk-graphics-shm PUBLIC ddk-system)
    target_include_directories (ddk-graphics-shm
        PRIVATE
            ../../libos/include
            ../../libc/include
    )
endif ()
