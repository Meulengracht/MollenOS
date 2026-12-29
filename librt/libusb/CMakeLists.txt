# Project setup
project (ValiUSB)
enable_language (C)

set (GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/sys_usb_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_usbhub_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_usbhost_service_client.c
)
set_source_files_properties (${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_library(libusb
    ${GENERATED_SOURCES}
    functions.c
    service.c
)
add_dependencies(libusb service_clients contract_clients)
target_link_libraries(libusb PUBLIC ddk-system)

target_include_directories(libusb PRIVATE ../libds/include ../libgracht/include ../libos/include ../libc/include)
target_include_directories(libusb
    PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/include>"
)

install(TARGETS libusb
    EXPORT ddk_targets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
    INCLUDES DESTINATION include
)
install(DIRECTORY include/ DESTINATION include)
