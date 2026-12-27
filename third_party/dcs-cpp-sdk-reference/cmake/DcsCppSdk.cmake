# DcsCppSdk.cmake — Drop-in CMake helper for DCS World 2.9.x Win64 MSVC C++20 mods
#
# Usage in a mod's CMakeLists.txt:
#   cmake_minimum_required(VERSION 3.24)
#   project(MyDcsMod LANGUAGES CXX)
#   include("${CMAKE_CURRENT_SOURCE_DIR}/third_party/dcs-cpp-sdk-reference/cmake/DcsCppSdk.cmake")
#
#   add_library(MyDcsMod SHARED src/mod_main.cpp)
#   dcs_configure_mod_target(MyDcsMod
#       LIBS CockpitBase edCore WorldGeneral wRadio FMBase lua
#   )

include_guard(GLOBAL)

if(POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
endif()

get_filename_component(DCS_CPP_SDK_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

function(dcs_configure_mod_target TARGET_NAME)
    if(NOT TARGET "${TARGET_NAME}")
        message(FATAL_ERROR "dcs_configure_mod_target: target '${TARGET_NAME}' does not exist.")
    endif()

    if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR
            "DCS World C++ mods MUST be compiled with 64-bit MSVC (cl.exe v143 or clang-cl targeting x86_64-pc-windows-msvc). "
            "MinGW/GCC uses the Itanium C++ ABI and will crash DCS World on virtual calls, multiple inheritance, and sret returns."
        )
    endif()

    cmake_parse_arguments(DCS_ARG "" "" "LIBS" ${ARGN})

    # Force Release UCRT (/MD, _ITERATOR_DEBUG_LEVEL=0) across all configurations
    # (including multi-config Visual Studio generators if --config Release was omitted),
    # because DCS World binaries link against Release msvcp140.dll / ucrtbase.dll.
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
        $<$<CONFIG:Debug>:NDEBUG>
    )

    target_compile_options("${TARGET_NAME}" PRIVATE
        /EHsc
        /Zc:__cplusplus
        /W4
        # Ensure _DEBUG is undef'd even if a multi-config generator defaults to Debug
        $<$<CONFIG:Debug>:/U_DEBUG>
    )

    set(_resolved_libs "")
    foreach(_dll_name IN LISTS DCS_ARG_LIBS)
        set(_def_path "${DCS_CPP_SDK_ROOT}/def/${_dll_name}.def")
        set(_prebuilt_lib "${DCS_CPP_SDK_ROOT}/def/lib/${_dll_name}.lib")

        if(NOT EXISTS "${_def_path}")
            message(FATAL_ERROR
                "dcs_configure_mod_target: unknown DCS import library '${_dll_name}' "
                "(expected '${_def_path}'). Check '${DCS_CPP_SDK_ROOT}/def/' for available .def files."
            )
        endif()

        if(EXISTS "${_prebuilt_lib}")
            list(APPEND _resolved_libs "${_prebuilt_lib}")
        else()
            set(_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/dcs_import_libs")
            file(MAKE_DIRECTORY "${_gen_dir}")
            set(_gen_lib "${_gen_dir}/${_dll_name}.lib")
            if(NOT TARGET "dcs_gen_implib_${_dll_name}")
                add_custom_command(
                    OUTPUT "${_gen_lib}"
                    COMMAND "${CMAKE_AR}" /nologo "/def:${_def_path}" /machine:x64 "/out:${_gen_lib}"
                    DEPENDS "${_def_path}"
                    COMMENT "Generating x64 import library ${_dll_name}.lib from ${_dll_name}.def"
                    VERBATIM
                )
                add_custom_target("dcs_gen_implib_${_dll_name}" DEPENDS "${_gen_lib}")
            endif()
            add_dependencies("${TARGET_NAME}" "dcs_gen_implib_${_dll_name}")
            list(APPEND _resolved_libs "${_gen_lib}")
        endif()
    endforeach()

    if(_resolved_libs)
        target_link_libraries("${TARGET_NAME}" PRIVATE ${_resolved_libs})
    endif()
endfunction()
