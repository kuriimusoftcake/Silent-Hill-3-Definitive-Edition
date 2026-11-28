cmake_minimum_required(VERSION 3.24)
project(SH3DEInstaller LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

get_filename_component(SH3_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(SH3DE_PAYLOAD_ZIP "" CACHE FILEPATH "Path to payload.zip embedded as RCDATA")

set(SH3DE_ICON_DEFINE "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/sh3de.ico")
    set(SH3DE_ICON_DEFINE "#define HAVE_APP_ICON 1")
endif()

set(SH3DE_PAYLOAD_DEFINE "")
if(SH3DE_PAYLOAD_ZIP AND EXISTS "${SH3DE_PAYLOAD_ZIP}")
    file(TO_CMAKE_PATH "${SH3DE_PAYLOAD_ZIP}" _payload_cmake)
    set(SH3DE_PAYLOAD_DEFINE "#define PAYLOAD_ZIP_FILE \"${_payload_cmake}\"")
endif()

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/payload_rc_path.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/payload_rc_path.h"
    @ONLY
)

add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)

set(IMGUI_DIR "${SH3_ROOT}/tools/deps/imgui")
add_library(installer_imgui STATIC
    "${IMGUI_DIR}/imgui.cpp"
    "${IMGUI_DIR}/imgui_draw.cpp"
    "${IMGUI_DIR}/imgui_tables.cpp"
    "${IMGUI_DIR}/imgui_widgets.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_win32.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_dx11.cpp"
)
target_include_directories(installer_imgui PUBLIC
    "${IMGUI_DIR}"
    "${IMGUI_DIR}/backends"
)
if(MSVC)
    target_compile_options(installer_imgui PRIVATE /W0 /O2)
endif()

add_library(installer_miniz STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/miniz_impl.c"
)
target_include_directories(installer_miniz PUBLIC
    "${SH3_ROOT}/tools/deps/miniz"
)
if(MSVC)
    target_compile_options(installer_miniz PRIVATE /W0 /O2)
endif()

function(sh3de_configure_installer_target TGT_NAME)
    target_include_directories(${TGT_NAME} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}"
        "${SH3_ROOT}/tools/deps/FidelityFX-SDK/Kits/OpenSource/stb"
        "${SH3_ROOT}/tools/deps/miniz"
    )
    target_link_libraries(${TGT_NAME} PRIVATE
        installer_imgui
        d3d11
        dxgi
        bcrypt
        ole32
        shell32
        uuid
        dwmapi
        shlwapi
        comdlg32
        advapi32
        gdi32
        user32
    )
    if(MSVC)
        target_compile_options(${TGT_NAME} PRIVATE /W3 /wd4244 /wd4267 /wd4996 /O2 /EHsc)
    endif()
    if(SH3DE_PAYLOAD_ZIP AND EXISTS "${SH3DE_PAYLOAD_ZIP}")
        set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/installer.rc" PROPERTIES
            OBJECT_DEPENDS "${SH3DE_PAYLOAD_ZIP}"
        )
    endif()
endfunction()

add_executable(SH3DE_Uninstall WIN32
    "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/installer.rc"
)
target_compile_definitions(SH3DE_Uninstall PRIVATE SH3DE_UNINSTALLER_ONLY=1)
sh3de_configure_installer_target(SH3DE_Uninstall)

add_executable(SH3DE_Setup WIN32
    "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/installer.rc"
)
target_link_libraries(SH3DE_Setup PRIVATE installer_miniz)
sh3de_configure_installer_target(SH3DE_Setup)
