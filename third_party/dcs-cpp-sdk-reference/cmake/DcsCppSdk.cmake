# DcsCppSdk.cmake — CMake helper for DCS World 2.9.x Win64 MSVC C++20 mods
include_guard(GLOBAL)

get_filename_component(DCS_CPP_SDK_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

function(dcs_configure_mod_target TARGET_NAME)
    if(NOT TARGET "${TARGET_NAME}")
        message(FATAL_ERROR "dcs_configure_mod_target: target '${TARGET_NAME}' does not exist.")
    endif()

    if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR
            "DCS World C++ mods MUST be compiled with 64-bit MSVC (cl.exe x64)."
        )
    endif()

    cmake_parse_arguments(DCS_ARG "" "" "LIBS" ${ARGN})

    # Force Release UCRT (/MD, _ITERATOR_DEBUG_LEVEL=0) across all configs
    # to match DCS World's msvcp140.dll / ucrtbase.dll runtime.
    set_target_properties("${TARGET_NAME}" PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        MSVC_RUNTIME_LIBRARY "MultiThreadedDLL"
        MSVC_DEBUG_INFORMATION_FORMAT "Embedded"
    )

    target_include_directories("${TARGET_NAME}" PRIVATE
        "${DCS_CPP_SDK_ROOT}/include"
    )

    target_compile_definitions("${TARGET_NAME}" PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
        _ITERATOR_DEBUG_LEVEL=0
        NDEBUG
    )

    target_compile_options("${TARGET_NAME}" PRIVATE
        /EHsc
        /Zc:__cplusplus
        /W4
        $<$<CONFIG:Debug>:/U_DEBUG>
    )

    set(_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/dcs_import_libs")
    file(MAKE_DIRECTORY "${_gen_dir}")

    set(_resolved_libs "")
    foreach(_lib_name IN LISTS DCS_ARG_LIBS)
        set(_def_path "${DCS_CPP_SDK_ROOT}/def/${_lib_name}.def")
        if(NOT EXISTS "${_def_path}")
            message(FATAL_ERROR
                "dcs_configure_mod_target: missing DCS .def file '${_def_path}'."
            )
        endif()

        set(_gen_lib "${_gen_dir}/${_lib_name}.lib")
        if(NOT TARGET "dcs_gen_implib_${_lib_name}")
            add_custom_command(
                OUTPUT "${_gen_lib}"
                COMMAND "${CMAKE_LINKER}" /lib /nologo
                    "/def:${_def_path}" /machine:x64 "/out:${_gen_lib}"
                DEPENDS "${_def_path}"
                COMMENT "Generating x64 import library ${_lib_name}.lib from ${_lib_name}.def"
                VERBATIM
            )
            add_custom_target("dcs_gen_implib_${_lib_name}" DEPENDS "${_gen_lib}")
        endif()
        add_dependencies("${TARGET_NAME}" "dcs_gen_implib_${_lib_name}")
        list(APPEND _resolved_libs "${_gen_lib}")
    endforeach()

    if(_resolved_libs)
        target_link_libraries("${TARGET_NAME}" PRIVATE ${_resolved_libs})
    endif()
endfunction()
