# Project setup
project (ValiDDKSystem)
enable_language (C)

# Nasm is only used for x86 and x86_64 architectures
if (VALI_ARCH STREQUAL "i386" OR VALI_ARCH STREQUAL "amd64")
    enable_language(ASM_NASM)
    set (CMAKE_ASM_NASM_OBJECT_FORMAT ${NASM_DEFAULT_FORMAT})
endif ()

# The gracht client stubs that are built into ddk-system. Each name is a protocol
# under protocols/, and its generated header and source are found in the
# protocols build directory.
set (PROTOCOL_CLIENTS
    sys_device
)

set (GENERATED_SOURCES "")
foreach (PROTOCOL_CLIENT ${PROTOCOL_CLIENTS})
    list (APPEND GENERATED_SOURCES
        ${CMAKE_BINARY_DIR}/protocols/${PROTOCOL_CLIENT}_service_client.h
        ${CMAKE_BINARY_DIR}/protocols/${PROTOCOL_CLIENT}_service_client.c
    )
endforeach ()
set_source_files_properties ( ${GENERATED_SOURCES} PROPERTIES GENERATED TRUE )

if (VALI_ARCH STREQUAL "i386" OR VALI_ARCH STREQUAL "amd64")
    set(ASM_SOURCES arch/${VALI_ARCH}/_io.s)
    set_source_files_properties(${ASM_SOURCES} PROPERTIES LANGUAGE ASM_NASM)
endif ()

add_library(ddk-system
    ${GENERATED_SOURCES}
    ${ASM_SOURCES}

    core/capabilities.c
    core/debug.c
    core/power.c
    core/video.c

    devices/acpi-evaluate.c
    devices/clock.c
    devices/connections.c
    devices/controller.c
    devices/device.c
    devices/display.c
    devices/firmware-node.c
    devices/gpio-line.c
    devices/resources.c
    devices/supply.c

    dma/attachment.c
    dma/buffer.c
    dma/chunk.c
    dma/context.c
    dma/fence.c
    dma/mapping.c
    dma/region.c
    dma/resource.c

    firmware/acpi.c
    firmware/firmware.c

    initrd/filter.c
    initrd/ramdisk.c

    interrupts/bus.c
    interrupts/interrupt.c
    interrupts/pci.c

    io/deviceio.c

    ipc/request-wait.c

    # Code from other projects, kept as it was written.
    third_party/aplib/depacks.c
    third_party/bget/bytepool.c

    utils/bufferpool.c
    utils/time.c
)
add_dependencies(ddk-system service_clients)
target_include_directories(ddk-system
    PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/include>"
)

# avoid using target_link_libraries for the RT libraries as it could result
# in cyclic dependencies, and most are static libraries and do not actually really
# depend on each other
target_include_directories(ddk-system PRIVATE
    ../../../tools/rd/libvafs/include
    ../../libgracht/include
    ../../libds/include
    ../../libos/include
    ../../libc/include
)

install(TARGETS ddk-system
    EXPORT ddk_targets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
    INCLUDES DESTINATION include
)
install(DIRECTORY ../include/ DESTINATION include)
install(DIRECTORY ../../../protocols/ DESTINATION share/vali/protocols)
