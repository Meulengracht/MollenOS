add_ddk_library (ddk-virtio
    SOURCES
        pci.c
        queue.c
)
if (VALI_BUILD)
    # Match libusb/ddk-system: keep non-exported RT targets out of ddk_targets.
    target_link_libraries (ddk-virtio PUBLIC ddk-system)
    target_include_directories (ddk-virtio
        PUBLIC
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../libos/include>"
        PRIVATE
            ../../libgracht/include
            ../../libds/include
            ../../libc/include
    )
endif ()
