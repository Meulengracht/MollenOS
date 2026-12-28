# Module registration and layout-rule checks for kernel/arch/x86.
#
# Each folder under kernel/arch/x86 builds one static library via
# add_x86_module(). Public headers live in <module>/include/x86/ and are
# exported as a PUBLIC include path; private headers stay beside the sources.
# Because DEPENDS links privately, a module only sees public headers of the
# modules it lists.

option(VALI_X86_LAYOUT_ENFORCE "Fail configure on x86 module dependency violations" ON)

function(_x86_normalize_dir OUT_VAR PATH_IN)
    file(TO_CMAKE_PATH "${PATH_IN}" _norm)
    string(REGEX REPLACE "/+$" "" _norm "${_norm}")
    set(${OUT_VAR} "${_norm}" PARENT_SCOPE)
endfunction()

function(_x86_is_strictly_inside OUT_VAR PATH_IN PARENT_IN)
    string(FIND "${PATH_IN}" "${PARENT_IN}/" _pos)
    if (_pos EQUAL 0)
        set(${OUT_VAR} TRUE PARENT_SCOPE)
    else ()
        set(${OUT_VAR} FALSE PARENT_SCOPE)
    endif ()
endfunction()

# add_x86_module(<target> LAYER <1..8> [SHARED] SOURCES ... [DEPENDS ...])
# Registers one static kernel library and records its layer, directory, and
# module dependencies for configure-time layout validation.
function(add_x86_module TARGET_NAME)
    cmake_parse_arguments(ARG "SHARED" "LAYER" "SOURCES;DEPENDS" ${ARGN})

    if (ARG_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "add_x86_module(${TARGET_NAME}): unexpected arguments: ${ARG_UNPARSED_ARGUMENTS}")
    endif ()
    if (NOT DEFINED ARG_LAYER OR NOT ARG_LAYER MATCHES "^[1-8]$")
        message(FATAL_ERROR "add_x86_module(${TARGET_NAME}): LAYER must be an integer between 1 and 8")
    endif ()
    if (NOT ARG_SOURCES)
        message(FATAL_ERROR "add_x86_module(${TARGET_NAME}): SOURCES must not be empty")
    endif ()

    foreach (_src IN LISTS ARG_SOURCES)
        if (_src MATCHES "\\.s$")
            set_source_files_properties("${_src}" PROPERTIES LANGUAGE ASM_NASM)
        endif ()
    endforeach ()

    add_kernel_library(${TARGET_NAME} "" ${ARG_SOURCES})

    if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_include_directories(${TARGET_NAME} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    endif ()
    target_include_directories(${TARGET_NAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

    if (ARG_DEPENDS)
        target_link_libraries(${TARGET_NAME} PRIVATE ${ARG_DEPENDS})
    endif ()

    _x86_normalize_dir(_module_dir "${CMAKE_CURRENT_SOURCE_DIR}")
    if (ARG_SHARED)
        set(_is_shared TRUE)
    else ()
        set(_is_shared FALSE)
    endif ()

    set_target_properties(${TARGET_NAME} PROPERTIES
        VALI_X86_MODULE TRUE
        VALI_X86_LAYER "${ARG_LAYER}"
        VALI_X86_SHARED "${_is_shared}"
        VALI_X86_DIR "${_module_dir}"
        VALI_X86_DEPENDS "${ARG_DEPENDS}"
    )
    set_property(GLOBAL APPEND PROPERTY VALI_X86_MODULES "${TARGET_NAME}")
endfunction()

# Validates layer ordering, tree direction, shared-child scoping, and acyclicity
# across all targets registered with add_x86_module().
function(_x86_check_module_rules)
    get_property(_modules GLOBAL PROPERTY VALI_X86_MODULES)
    if (NOT _modules)
        return()
    endif ()

    set(_violations "")

    foreach (_mod IN LISTS _modules)
        get_target_property(_m_layer "${_mod}" VALI_X86_LAYER)
        get_target_property(_m_dir "${_mod}" VALI_X86_DIR)
        get_target_property(_m_deps "${_mod}" VALI_X86_DEPENDS)
        get_target_property(_m_link "${_mod}" LINK_LIBRARIES)
        if (NOT _m_deps)
            set(_m_deps "")
        endif ()
        if (_m_link)
            list(APPEND _m_deps ${_m_link})
        endif ()
        if (NOT _m_deps)
            set("_resolved_deps_${_mod}" "")
            continue()
        endif ()
        list(REMOVE_DUPLICATES _m_deps)
        set("_resolved_deps_${_mod}" "${_m_deps}")

        _x86_normalize_dir(_m_dir "${_m_dir}")
        foreach (_dep IN LISTS _m_deps)
            if (NOT TARGET "${_dep}")
                continue()
            endif ()
            get_target_property(_d_is_mod "${_dep}" VALI_X86_MODULE)
            if (NOT _d_is_mod)
                continue()
            endif ()

            if (_dep STREQUAL _mod)
                list(APPEND _violations "${_mod}: module cannot depend on itself")
                continue()
            endif ()

            get_target_property(_d_layer "${_dep}" VALI_X86_LAYER)
            get_target_property(_d_dir "${_dep}" VALI_X86_DIR)
            get_target_property(_d_shared "${_dep}" VALI_X86_SHARED)
            _x86_normalize_dir(_d_dir "${_d_dir}")
            cmake_path(GET _d_dir PARENT_PATH _d_parent)
            _x86_normalize_dir(_d_parent "${_d_parent}")

            _x86_is_strictly_inside(_d_inside_m "${_d_dir}" "${_m_dir}")
            _x86_is_strictly_inside(_m_inside_d "${_m_dir}" "${_d_dir}")
            _x86_is_strictly_inside(_m_inside_d_parent "${_m_dir}" "${_d_parent}")

            if (_d_layer GREATER _m_layer)
                list(APPEND _violations
                    "${_mod} (L${_m_layer}) depends on higher-layer module ${_dep} (L${_d_layer})")
            elseif (_d_layer EQUAL _m_layer)
                set(_same_layer_ok FALSE)
                if (_d_inside_m)
                    # Rule 3: parent may depend downward on its children.
                    set(_same_layer_ok TRUE)
                elseif (_d_shared AND _m_inside_d_parent AND NOT _m_dir STREQUAL _d_dir AND NOT _m_inside_d)
                    # Rule 4: a SHARED child may be used by siblings and their descendants under its parent.
                    set(_same_layer_ok TRUE)
                endif ()

                if (NOT _same_layer_ok)
                    list(APPEND _violations
                        "${_mod} (L${_m_layer}, ${_m_dir}) has disallowed same-layer dependency on ${_dep} (${_d_dir}, SHARED=${_d_shared})")
                endif ()
            else ()
                # Rule 5: lower-layer dependency is allowed unless one directory contains the other.
                if (_d_inside_m OR _m_inside_d)
                    list(APPEND _violations
                        "${_mod} (L${_m_layer}, ${_m_dir}) and lower-layer ${_dep} (L${_d_layer}, ${_d_dir}) must not share an ancestor directory")
                endif ()
            endif ()
        endforeach ()
    endforeach ()

    # Detect dependency cycles among registered x86 modules by iteratively
    # removing modules that have no remaining internal dependencies.
    set(_remaining ${_modules})
    set(_progress TRUE)
    while (_remaining AND _progress)
        set(_progress FALSE)
        set(_next_remaining "")
        foreach (_mod IN LISTS _remaining)
            set(_m_deps "${_resolved_deps_${_mod}}")
            set(_has_active_dep FALSE)
            if (_m_deps)
                foreach (_dep IN LISTS _m_deps)
                    list(FIND _remaining "${_dep}" _idx)
                    if (NOT _idx EQUAL -1)
                        set(_has_active_dep TRUE)
                        break()
                    endif ()
                endforeach ()
            endif ()
            if (_has_active_dep)
                list(APPEND _next_remaining "${_mod}")
            else ()
                set(_progress TRUE)
            endif ()
        endforeach ()
        set(_remaining ${_next_remaining})
    endwhile ()

    if (_remaining)
        string(JOIN ", " _cycle_list ${_remaining})
        list(APPEND _violations "dependency cycle involving modules: ${_cycle_list}")
    endif ()

    if (_violations)
        string(JOIN "\n  " _report ${_violations})
        if (VALI_X86_LAYOUT_ENFORCE)
            message(FATAL_ERROR "x86 module layout violations:\n  ${_report}")
        else ()
            message(WARNING "x86 module layout violations:\n  ${_report}")
        endif ()
    endif ()
endfunction()
