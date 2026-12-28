# x86 uses NASM for assembling
enable_language(ASM_NASM)

include(${CMAKE_CURRENT_LIST_DIR}/X86Module.cmake)

if (VALI_ARCH STREQUAL "i386")
    set(VALI_X86_WIDTH "x32")
elseif (VALI_ARCH STREQUAL "amd64")
    set(VALI_X86_WIDTH "x64")
else ()
    message(FATAL_ERROR "Unsupported x86 VALI_ARCH: ${VALI_ARCH}")
endif ()

add_subdirectory(cpu)
add_subdirectory(memory)
add_subdirectory(descriptors)
add_subdirectory(firmware)
add_subdirectory(console)
add_subdirectory(power)
add_subdirectory(interrupts)
add_subdirectory(iommu)
add_subdirectory(timer)
add_subdirectory(exceptions)
add_subdirectory(thread)
add_subdirectory(smp)
add_subdirectory(boot)

cmake_language(DEFER CALL _x86_check_module_rules)
