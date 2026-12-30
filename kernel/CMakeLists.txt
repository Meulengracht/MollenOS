if (__BUILD_UNIT_TESTS)
	# add all targets that support unit testing
	add_subdirectory (memory)
	return ()
endif ()

enable_language (C)

# ARM kernel code must not acquire implicit FP/SIMD state dependencies.
if (VALI_ARCH STREQUAL "aarch64")
    set(VALI_KERNEL_REGISTER_FLAGS -mgeneral-regs-only -march=armv8-a -mno-outline-atomics -ffixed-x18 -mstrict-align)
elseif (VALI_ARCH STREQUAL "amd64" OR VALI_ARCH STREQUAL "i386")
    # Nobody saves the x87 and vector registers when an interrupt or a system call
    # enters the kernel, so kernel code must not use them. This flag forbids all of
    # them to the compiler. testing/kernel_registers_test.py checks the built kernel.
    set(VALI_KERNEL_REGISTER_FLAGS -mgeneral-regs-only)
else ()
    message(FATAL_ERROR "No kernel register policy for ${VALI_ARCH}")
endif ()

# Configure include paths
include_directories (
    ${CMAKE_BINARY_DIR}
    ${CMAKE_BINARY_DIR}/protocols
    include
    ../librt/libfdt/include
    ../boot/include
    ../librt/libgracht/include
    ../librt/libacpi/source/include
    ../librt/libds/include
    ../librt/libddk/system/include
    ../librt/libos/include
    ../librt/libc/include
)

# macro for adding subfolders as seperate projects
macro (add_kernel_library)
	if (${ARGC} GREATER_EQUAL 3)
		set (SERVICE_SOURCES "${ARGN}")
		list (POP_FRONT SERVICE_SOURCES) # target
		list (POP_FRONT SERVICE_SOURCES) # compile flags

		add_library(${ARGV0} STATIC ${SERVICE_SOURCES})
		target_compile_options(${ARGV0}
				PRIVATE "$<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:${VALI_KERNEL_REGISTER_FLAGS};-DUNICODE;-DLIBC_KERNEL;-D__LIBDS_KERNEL__>"
		)
		target_link_libraries(vali-core ${ARGV0})
	else ()
		message (FATAL_ERROR "Not enough parameters for add_kernel_library")
	endif ()
endmacro ()

# Configure source files
add_executable (vali-core
    ../librt/libos/volatile.c
    capabilities.c
    debug.c
    deviceio.c
    ipc.c
    machine.c
)

if (VALI_ARCH STREQUAL "amd64" OR VALI_ARCH STREQUAL "i386")
    # The page table code calls the atomic functions of the compiler runtime, as the
    # tables are packed structures. The runtime is built for programs, and its copy of
    # this file uses vector registers. The kernel builds its own copy with its own
    # flags. The linker then does not take the one of the runtime.
    target_sources(vali-core PRIVATE ../librt/compiler-rt/lib/builtins/atomic.c)
endif ()

# add all subprojects after defining the vali-core target
# so dependencies gets properly added
add_subdirectory(api)
add_subdirectory(arch)
add_subdirectory(components)
add_subdirectory(firmware)
add_subdirectory(handles)
add_subdirectory(interrupts)
add_subdirectory(memory)
add_subdirectory(output)
add_subdirectory(sync)
add_subdirectory(threads)
add_subdirectory(utils)

if (VALI_ARCH STREQUAL "aarch64")
    # Early VBoot reads occur with MMU off; packed fields must not fault.
    target_compile_options(vali-core PRIVATE -mstrict-align)
    set(VALI_KERNEL_LINK_BASE "0x48000000")
    set(VALI_KERNEL_RELOCATION_FLAGS "")
else ()
    set(VALI_KERNEL_LINK_BASE "0x100000")
    set(VALI_KERNEL_RELOCATION_FLAGS "-Xlinker -fixed")
endif ()

set_target_properties (
	vali-core
	PROPERTIES
        LINK_FLAGS "-Xlinker -entry:kentry ${VALI_KERNEL_RELOCATION_FLAGS} -Xlinker -base:\"${VALI_KERNEL_LINK_BASE}\" -Xlinker -manifest:no"
		OUTPUT_NAME "kernel"
        SUFFIX ".mos"
)
target_compile_options(vali-core
	PRIVATE "$<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:${VALI_KERNEL_REGISTER_FLAGS};-DUNICODE;-DLIBC_KERNEL;-D__LIBDS_KERNEL__>"
)

# add additional link libraries from out of this tree
target_link_libraries(vali-core libdsk libk librt)

# setup kernel for boot folder
install(TARGETS vali-core
    ARCHIVE DESTINATION boot-assets/lib
    LIBRARY DESTINATION boot-assets/lib
    RUNTIME DESTINATION boot/payload
)
