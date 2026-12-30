cmake_minimum_required(VERSION 3.25)
cmake_policy(SET CMP0141 NEW)
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "Embedded")

project(DcsDatalinkBridge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" DCS_BRIDGE_VERSION_LINES LIMIT_COUNT 1)
if(NOT DCS_BRIDGE_VERSION_LINES)
    message(FATAL_ERROR "Missing or empty VERSION file at repository root.")
endif()
list(GET DCS_BRIDGE_VERSION_LINES 0 DCS_BRIDGE_VERSION)
string(STRIP "${DCS_BRIDGE_VERSION}" DCS_BRIDGE_VERSION)
if(NOT DCS_BRIDGE_VERSION MATCHES "^v[0-9]+\\.[0-9]+\\.[0-9]+(-rc[1-9][0-9]*)?$")
    message(FATAL_ERROR "Invalid VERSION '${DCS_BRIDGE_VERSION}' (expected vMAJOR.MINOR.PATCH).")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "DcsDatalinkBridge requires 64-bit MSVC (x64).")
endif()

function(dcs_apply_msvc_settings TARGET_NAME CRT_LIB)
    set_target_properties(${TARGET_NAME} PROPERTIES
        MSVC_RUNTIME_LIBRARY "${CRT_LIB}"
        MSVC_DEBUG_INFORMATION_FORMAT "Embedded"
    )
    target_compile_definitions(${TARGET_NAME} PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
        _ITERATOR_DEBUG_LEVEL=0
        NDEBUG
    )
    target_compile_options(${TARGET_NAME} PRIVATE
        /EHsc /Zc:__cplusplus /W4 /WX $<$<CONFIG:Debug>:/U_DEBUG>
    )
endfunction()

add_library(DatalinkBridgeCore STATIC
    src/bridge_core.cpp
)
dcs_apply_msvc_settings(DatalinkBridgeCore "MultiThreadedDLL")
target_include_directories(DatalinkBridgeCore PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")

include("${CMAKE_CURRENT_SOURCE_DIR}/third_party/dcs-cpp-sdk-reference/cmake/DcsCppSdk.cmake")

add_library(DatalinkBridge SHARED
    src/dcs_codec_adapter.cpp
    src/rf_bridge_node.cpp
)
target_link_libraries(DatalinkBridge PRIVATE DatalinkBridgeCore)
dcs_configure_mod_target(DatalinkBridge
    LIBS wRadio edCore WorldGeneral edObjects World lua
)
target_compile_definitions(DatalinkBridge PRIVATE "DCS_BRIDGE_VERSION=\"${DCS_BRIDGE_VERSION}\"")
target_compile_options(DatalinkBridge PRIVATE /WX)
target_link_options(DatalinkBridge PRIVATE /Brepro "/PDBALTPATH:%_PDB%")

add_library(DatalinkBridgeMsiCA SHARED
    src/installer/msi_custom_actions.cpp
)
dcs_apply_msvc_settings(DatalinkBridgeMsiCA "MultiThreaded")
foreach(CFG "" _RELEASE _DEBUG _RELWITHDEBINFO _MINSIZEREL)
    set_target_properties(DatalinkBridgeMsiCA PROPERTIES
        "RUNTIME_OUTPUT_DIRECTORY${CFG}" "${CMAKE_BINARY_DIR}"
        "LIBRARY_OUTPUT_DIRECTORY${CFG}" "${CMAKE_BINARY_DIR}"
        "ARCHIVE_OUTPUT_DIRECTORY${CFG}" "${CMAKE_BINARY_DIR}/lib"
    )
endforeach()
target_include_directories(DatalinkBridgeMsiCA PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(DatalinkBridgeMsiCA PRIVATE UNICODE _UNICODE)
target_link_libraries(DatalinkBridgeMsiCA PRIVATE msi shell32 ole32)
target_link_options(DatalinkBridgeMsiCA PRIVATE /Brepro "/PDBALTPATH:%_PDB%")
