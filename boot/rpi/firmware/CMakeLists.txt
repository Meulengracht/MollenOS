# This CMakeLists.txt file is used to install the Raspberry Pi bootloader.
# We only copy all the included boot-asset files to the deployment directory.
# The boot asset files contain
# - start.elf
# - fixup.dat
# - bootcode.bin
# - kernel.img
# - config.txt (written from config.txt.in, see below)
# - cmdline.txt
# - overlays/
# - *.dtb
# They will be installed into ${VALI_PATH_BOOT_ASSETS}

# config.txt.in is the only source of config.txt. Some of the options
# are written based on the CMake options.
if (VALI_RPI5_EARLY_SERIAL)
    set (VALI_RPI_ENABLE_RP1_UART 1)
    set (VALI_RPI_PCIEX4_RESET 0)
else ()
    set (VALI_RPI_ENABLE_RP1_UART 0)
    set (VALI_RPI_PCIEX4_RESET 1)
endif ()

configure_file (
    ${CMAKE_CURRENT_SOURCE_DIR}/config.txt.in
    ${CMAKE_CURRENT_BINARY_DIR}/config.txt
    @ONLY
)

install(
    FILES ${CMAKE_CURRENT_BINARY_DIR}/config.txt
    DESTINATION ${VALI_PATH_BOOT_ASSETS}
    COMPONENT rpi-firmware
)

install(
    DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/
    DESTINATION ${VALI_PATH_BOOT_ASSETS}
    COMPONENT rpi-firmware
    FILES_MATCHING
    PATTERN "start*.elf"
    PATTERN "fixup*.dat"
    PATTERN "bootcode.bin"
    PATTERN "cmdline.txt"
    PATTERN "overlays"
    PATTERN "*.dtb"
    PATTERN "*.dtbo"
)
