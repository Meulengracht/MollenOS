include_guard (GLOBAL)

# Defines a static driver class library under librt/libddk/.
# When VALI_BUILD is set, the target compiles with -Wno-address-of-packed-member,
# installs into the SDK export set (ddk_targets), and installs its include/
# directory if present. Standalone host test builds skip Vali-specific flags
# and install rules.
#
# Usage:
#   add_ddk_library(<target> [EXPORT_NAME <name>] SOURCES <src>...)
function (add_ddk_library TARGET_NAME)
    cmake_parse_arguments (DDK_LIB "" "EXPORT_NAME" "SOURCES" ${ARGN})
    if (NOT DDK_LIB_SOURCES)
        message (FATAL_ERROR "add_ddk_library(${TARGET_NAME}) requires SOURCES")
    endif ()

    add_library (${TARGET_NAME} STATIC ${DDK_LIB_SOURCES})

    if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_include_directories (${TARGET_NAME}
            PUBLIC
                "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
                "$<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/include>"
        )
    endif ()

    if (VALI_BUILD)
        target_compile_options (${TARGET_NAME} PRIVATE -Wno-address-of-packed-member)
        if (DDK_LIB_EXPORT_NAME)
            set_target_properties (${TARGET_NAME} PROPERTIES EXPORT_NAME ${DDK_LIB_EXPORT_NAME})
        endif ()
        install (TARGETS ${TARGET_NAME}
            EXPORT ddk_targets
            ARCHIVE DESTINATION lib
            LIBRARY DESTINATION lib
            RUNTIME DESTINATION bin
            INCLUDES DESTINATION include
        )
        if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/include")
            install (DIRECTORY include/ DESTINATION include)
        endif ()
    endif ()
endfunction ()
