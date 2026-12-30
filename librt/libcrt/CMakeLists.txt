project (ValiCRT)
enable_language (C)

if (VALI_ARCH STREQUAL "i386")
    enable_language(ASM_NASM)
    set (CMAKE_ASM_NASM_OBJECT_FORMAT ${NASM_DEFAULT_FORMAT})
endif ()

set(MSCRT_SOURCES "")
if (VALI_ARCH STREQUAL "i386")
    set(MSCRT_SOURCES 
        mscrt/_alldiv.s
        mscrt/_alldvrm.s
        mscrt/_aulldiv.s
        mscrt/_aulldvrm.s
        mscrt/_aullrem.s
        mscrt/_aullshr.s
        mscrt/_constants.s
        mscrt/_ints.s
        mscrt/_llmul.s
        mscrt/_llrem.s
        mscrt/_llshl.s
        mscrt/_llshr.s
    )

    # Add support for .s extension
    set_source_files_properties(${MSCRT_SOURCES} PROPERTIES LANGUAGE ASM_NASM)
endif ()

add_library(libcrt
    ${MSCRT_SOURCES}
    crt/argparse.c
    crt/crtinit.c
    crt/crtcoff.c
    crt/crtrelocs.c

    client.c
    console.c
    library.c
    module.c
    module-dev.c
    server-events.c
    service.c
)
target_include_directories(
    libcrt PRIVATE
    ../libddk/system/include
    ../libgracht/include
    ../libds/include
    ../libos/include
    ../libc/include
)

# code in modules-dev uses the contracts
add_dependencies(libcrt service_clients contract_servers)

install(TARGETS libcrt
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)
