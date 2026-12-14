if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_HidCommon)
endif ()

enable_language(C)

# The HID common: the report descriptor parser and the report handler, which
# turns input reports into key, button and pointer events. It knows nothing of
# the bus the reports travel on. A transport module (hid for USB) links this
# library, reads the descriptor and the reports from its bus, and says where
# the events go (hid.h). Nothing here may include a bus header.
add_library(hid-common STATIC
    hid.c
    report_parser.c
    report_handler.c
)

# The module macro (add_module_target in modules/CMakeLists.txt) gives a
# module's own sources -Wno-address-of-packed-member and links libds, libddk,
# c and librt. The same is repeated here, so these sources build with the
# flags a module source gets.
set_target_properties(hid-common
    PROPERTIES
        COMPILE_FLAGS "-Wno-address-of-packed-member"
)
target_link_libraries(hid-common PUBLIC libds libddk c librt)
target_include_directories(hid-common
    PRIVATE
        ../../../librt/libddk/include
        ../../../librt/libds/include
        ../../../librt/libc/include
)
