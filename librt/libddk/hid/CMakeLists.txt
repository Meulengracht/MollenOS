# HID report descriptor parser and input report handler. Knows nothing about
# the transport bus (USB, I2C, etc.).

include (${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake)

add_ddk_library (ddk-hid
    SOURCES
        hid.c
        report_parser.c
        report_handler.c
)
if (VALI_BUILD)
    # Match libusb/ddk-system: keep non-exported RT targets out of ddk_targets.
    target_link_libraries (ddk-hid PUBLIC ddk-system)
    target_include_directories (ddk-hid
        PRIVATE
            ../../libds/include
            ../../libos/include
            ../../libc/include
    )
endif ()
