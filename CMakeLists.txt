cmake_minimum_required(VERSION 3.25)
if(POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
endif()
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "Embedded")

project(DcsDatalinkBridge LANGUAGES CXX)

file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" DCS_BRIDGE_VERSION_LINES LIMIT_COUNT 1)
if(NOT DCS_BRIDGE_VERSION_LINES)
    message(FATAL_ERROR "Missing or empty VERSION file at repository root.")
endif()
list(GET DCS_BRIDGE_VERSION_LINES 0 DCS_BRIDGE_VERSION)
string(STRIP "${DCS_BRIDGE_VERSION}" DCS_BRIDGE_VERSION)
if(NOT DCS_BRIDGE_VERSION MATCHES "^v[0-9]+\\.[0-9]+\\.[0-9]+(-rc[1-9][0-9]*)?$")
    message(FATAL_ERROR "Invalid VERSION '${DCS_BRIDGE_VERSION}' (expected vMAJOR.MINOR.PATCH or vMAJOR.MINOR.PATCH-rcN).")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "DcsDatalinkBridge requires 64-bit MSVC (x64).")
endif()

function(dcs_apply_common_msvc_settings TARGET_NAME)
    set_target_properties(${TARGET_NAME} PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        MSVC_RUNTIME_LIBRARY "MultiThreadedDLL"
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
        /EHsc
        /Zc:__cplusplus
        /W4
        /WX
        $<$<CONFIG:Debug>:/U_DEBUG>
    )
endfunction()

function(dcs_set_target_output_dir TARGET_NAME RUNTIME_DIR ARCHIVE_DIR)
    foreach(CFG "" _RELEASE _DEBUG _RELWITHDEBINFO _MINSIZEREL)
        set_target_properties(${TARGET_NAME} PROPERTIES
            "RUNTIME_OUTPUT_DIRECTORY${CFG}" "${RUNTIME_DIR}"
            "LIBRARY_OUTPUT_DIRECTORY${CFG}" "${RUNTIME_DIR}"
            "ARCHIVE_OUTPUT_DIRECTORY${CFG}" "${ARCHIVE_DIR}"
        )
    endforeach()
endfunction()

add_library(DatalinkBridgeCore STATIC
    src/octal_mapper.cpp
    src/rtti_checker.cpp
    src/shadow_vtable.cpp
    src/datalink_codec.cpp
    src/bridge_core.cpp
)
dcs_apply_common_msvc_settings(DatalinkBridgeCore)
target_include_directories(DatalinkBridgeCore PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")

include("${CMAKE_CURRENT_SOURCE_DIR}/third_party/dcs-cpp-sdk-reference/cmake/DcsCppSdk.cmake")

add_library(DatalinkBridge SHARED
    src/dcs_codec_adapter.cpp
    src/rf_bridge_node.cpp
    src/lua_module.cpp
)
target_link_libraries(DatalinkBridge PRIVATE DatalinkBridgeCore)
dcs_configure_mod_target(DatalinkBridge
    LIBS wRadio edCore WorldGeneral edObjects World lua
)
target_compile_definitions(DatalinkBridge PRIVATE "DCS_BRIDGE_VERSION=\"${DCS_BRIDGE_VERSION}\"")
target_compile_options(DatalinkBridge PRIVATE /WX)
target_link_options(DatalinkBridge PRIVATE "/PDBALTPATH:%_PDB%")

# ---------------------------------------------------------------------------
# Windows MSI CustomAction Helper DLL (never loaded by DCS.exe; static /MT)
# ---------------------------------------------------------------------------
add_library(DatalinkBridgeMsiCA SHARED
    src/installer/msi_custom_actions.cpp
)
set_target_properties(DatalinkBridgeMsiCA PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    MSVC_RUNTIME_LIBRARY "MultiThreaded"
    MSVC_DEBUG_INFORMATION_FORMAT "Embedded"
)
dcs_set_target_output_dir(DatalinkBridgeMsiCA "${CMAKE_BINARY_DIR}" "${CMAKE_BINARY_DIR}/lib")
target_include_directories(DatalinkBridgeMsiCA PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(DatalinkBridgeMsiCA PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _ITERATOR_DEBUG_LEVEL=0
    NDEBUG
)
target_compile_options(DatalinkBridgeMsiCA PRIVATE
    /EHsc
    /Zc:__cplusplus
    /W4
    /WX
    $<$<CONFIG:Debug>:/U_DEBUG>
)
target_link_libraries(DatalinkBridgeMsiCA PRIVATE msi shell32 ole32)
target_link_options(DatalinkBridgeMsiCA PRIVATE "/PDBALTPATH:%_PDB%")
