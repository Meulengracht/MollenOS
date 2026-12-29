# Umbrella project for ValiDDK and driver class libraries.
project (ValiDDK)

# librt/CMakeLists.txt adds libddk/system and libusb after libc before adding
# this directory, so ddk-usb-hci and the other driver class libraries can link
# ddk-system, libusb, c, and gracht as real CMake targets.
if (NOT TARGET ddk-system)
    add_subdirectory (system)
endif ()

include (${CMAKE_CURRENT_LIST_DIR}/DDKLibrary.cmake)

add_subdirectory (virtio)
add_subdirectory (eth)
add_subdirectory (hid)
add_subdirectory (platform)
add_subdirectory (i2c)
add_subdirectory (edid)
add_subdirectory (session-handle)
add_subdirectory (storage)
add_subdirectory (fs)
add_subdirectory (sd)
add_subdirectory (usb-hci)
add_subdirectory (display)
add_subdirectory (graphics)
add_subdirectory (graphics-shm)
