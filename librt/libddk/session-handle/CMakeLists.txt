# Kernel handle service behind session handles for graphics and display modules.

if (NOT COMMAND add_ddk_library)
    if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
        include ("${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
    elseif (DEFINED VALI_ROOT AND EXISTS "${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
        include ("${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
    endif ()
endif ()

add_ddk_library (ddk-session-handle
    SOURCES
        service.c
)
if (VALI_BUILD)
    # Match libusb/ddk-system: keep non-exported RT targets out of ddk_targets.
    target_link_libraries (ddk-session-handle PUBLIC ddk-system)
    target_include_directories (ddk-session-handle
        PRIVATE
            ../../libos/include
            ../../libc/include
    )
endif ()
