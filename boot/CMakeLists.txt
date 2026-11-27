# Project setup
project (vali-boot)

# On x86 platforms, enable NASM assembly language support
if (VALI_ARCH STREQUAL "amd64" OR VALI_ARCH STREQUAL "i386")
    enable_language (ASM_NASM)
    string(REPLACE " " ";" NASM_FEATURE_FLAGS "${FEATURE_FLAGS}")
endif ()

# Configure compilation options
if (VALI_BUILD)
    set (CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${VALI_PATH_DEPLOY})
    set (CMAKE_LIBRARY_OUTPUT_DIRECTORY ${VALI_PATH_DEPLOY})
    set (CMAKE_RUNTIME_OUTPUT_DIRECTORY ${VALI_PATH_DEPLOY})
endif ()

# Configure options
# Pick the default bootloaders for the target platform:
#   x86 (amd64, i386):  BIOS and UEFI.
#   aarch64 with rpi:   the Raspberry Pi bootloader.
#   anything else:      UEFI.
# The defaults only apply when an option is not in the cache yet. A value given
# with -D, or changed in the cache later, is kept on every configure run.
set(BOOTLOADER_BIOS_DEFAULT OFF)
set(BOOTLOADER_UEFI_DEFAULT OFF)
set(BOOTLOADER_RPI_DEFAULT  OFF)
if (VALI_ARCH STREQUAL "amd64" OR VALI_ARCH STREQUAL "i386")
    set(BOOTLOADER_BIOS_DEFAULT ON)
    set(BOOTLOADER_UEFI_DEFAULT ON)
elseif (VALI_ARCH STREQUAL "aarch64" AND VALI_PLATFORM STREQUAL "rpi")
    set(BOOTLOADER_RPI_DEFAULT ON)
else ()
    set(BOOTLOADER_UEFI_DEFAULT ON)
endif ()

option (BOOTLOADER_BIOS "Enable BIOS bootloader (amd64 and i386 only)" ${BOOTLOADER_BIOS_DEFAULT})
option (BOOTLOADER_UEFI "Enable UEFI bootloader" ${BOOTLOADER_UEFI_DEFAULT})
option (BOOTLOADER_RPI  "Enable Raspberry Pi bootloader (aarch64 with VALI_PLATFORM=rpi only)" ${BOOTLOADER_RPI_DEFAULT})

# Stop on combinations that cannot be built, instead of silently changing them.
if (BOOTLOADER_BIOS AND NOT (VALI_ARCH STREQUAL "amd64" OR VALI_ARCH STREQUAL "i386"))
    message(FATAL_ERROR "BOOTLOADER_BIOS requires VALI_ARCH=amd64 or i386 (got VALI_ARCH=${VALI_ARCH})")
endif ()
if (BOOTLOADER_RPI AND NOT (VALI_ARCH STREQUAL "aarch64" AND VALI_PLATFORM STREQUAL "rpi"))
    message(FATAL_ERROR "BOOTLOADER_RPI requires VALI_ARCH=aarch64 and VALI_PLATFORM=rpi "
        "(got VALI_ARCH=${VALI_ARCH}, VALI_PLATFORM=${VALI_PLATFORM})")
endif ()
if (NOT BOOTLOADER_BIOS AND NOT BOOTLOADER_UEFI AND NOT BOOTLOADER_RPI)
    message(FATAL_ERROR "No bootloader is enabled. Enable at least one of BOOTLOADER_BIOS, "
        "BOOTLOADER_UEFI or BOOTLOADER_RPI")
endif ()
message(STATUS "Bootloaders: BIOS=${BOOTLOADER_BIOS} UEFI=${BOOTLOADER_UEFI} RPI=${BOOTLOADER_RPI}")

# Only compile the x86 trampoline code on amd64 and i386
if (VALI_ARCH STREQUAL "amd64" OR VALI_ARCH STREQUAL "i386")
    add_custom_target(ap ALL DEPENDS "${VALI_PATH_DEPLOY}/ap.sys")
    add_custom_command(OUTPUT "${VALI_PATH_DEPLOY}/ap.sys"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${VALI_PATH_DEPLOY}"
        COMMAND "${CMAKE_ASM_NASM_COMPILER}" -f bin -D${VALI_ARCH} -D__${VALI_ARCH}__ ${NASM_FEATURE_FLAGS} -o "${VALI_PATH_DEPLOY}/ap.sys" ap.asm
        VERBATIM
        COMMENT "Compiling trampoline code"
        DEPENDS ap.asm
    )
endif ()

if (BOOTLOADER_BIOS)
    add_subdirectory(bios)
endif ()

if (BOOTLOADER_UEFI)
    # We unfortunately need to provide a different compiler environment
    # so we need to include this as an external project
    include(ExternalProject)
    ExternalProject_Add(uefi
            SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/uefi
            CMAKE_ARGS
                -DCMAKE_C_COMPILER:PATH=${CMAKE_C_COMPILER}
                -DCMAKE_C_COMPILER_FORCED=ON
                -DEDK_NASM_EXECUTABLE:FILEPATH=${CMAKE_ASM_NASM_COMPILER}
                -DCMAKE_INSTALL_PREFIX:PATH=${VALI_PATH_BOOT_ASSETS}
                -DVALI_ARCH=${VALI_ARCH}

    )
endif ()

if (BOOTLOADER_RPI)
    add_subdirectory(rpi)
endif ()
