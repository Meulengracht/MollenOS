# aarch64 uses Clang for assembling
enable_language(ASM)

include(${CMAKE_CURRENT_LIST_DIR}/Arm64Module.cmake)

# The GIC port currently acknowledges one active interrupt per CPU and keeps
# DAIF.I masked throughout handling. Nested handling needs its own token stack.
if (VALI_ENABLE_NESTED_IRQS)
    message(FATAL_ERROR "AArch64 does not yet support VALI_ENABLE_NESTED_IRQS")
endif ()

add_subdirectory(cpu)
add_subdirectory(platform)
add_subdirectory(memory)
add_subdirectory(psci)
add_subdirectory(firmware)
add_subdirectory(timer)
add_subdirectory(console)
add_subdirectory(interrupts)
add_subdirectory(iommu)
add_subdirectory(exceptions)
add_subdirectory(thread)
add_subdirectory(smp)
add_subdirectory(boot)
add_subdirectory(boards)

cmake_language(DEFER CALL _arm64_check_module_rules)
