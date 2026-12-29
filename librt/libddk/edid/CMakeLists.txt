# EDID parser and mode-list builder. Has no hardware code and calls no service.

if (NOT COMMAND add_ddk_library)
    if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
        include ("${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
    elseif (DEFINED VALI_ROOT AND EXISTS "${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
        include ("${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
    endif ()
endif ()

add_ddk_library (ddk-edid
    SOURCES
        edid.c
        modes.c
        tables.c
)
if (VALI_BUILD)
    target_include_directories (ddk-edid
        PRIVATE
            ../../libos/include
            ../../libc/include
    )
endif ()
