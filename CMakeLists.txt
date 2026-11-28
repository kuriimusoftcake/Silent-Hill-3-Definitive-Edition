cmake_minimum_required(VERSION 3.24)
project(SH3Recomp LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)

file(GLOB SH3_RECOMP_GEN CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/recomp/gen/*.c")
add_library(sh3_recomp STATIC
    ${SH3_RECOMP_GEN}
    "${CMAKE_SOURCE_DIR}/src/recomp/manual_overrides.c"
)
target_include_directories(sh3_recomp PUBLIC "${CMAKE_SOURCE_DIR}/src/recomp/gen")
if(MSVC)
    target_compile_options(sh3_recomp PRIVATE /O2 /w /std:c11)
endif()

set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_SOURCE_DIR}/tools/deps/SDL" "${CMAKE_BINARY_DIR}/deps/SDL" EXCLUDE_FROM_ALL)

add_library(d3d12ma STATIC
    "${CMAKE_SOURCE_DIR}/tools/deps/D3D12MA/src/D3D12MemAlloc.cpp"
)
target_include_directories(d3d12ma PUBLIC "${CMAKE_SOURCE_DIR}/tools/deps/D3D12MA/include")
if(MSVC)
    target_compile_options(d3d12ma PRIVATE /W0)
endif()

set(IMGUI_DIR "${CMAKE_SOURCE_DIR}/tools/deps/imgui")
add_library(imgui_dx12 STATIC
    "${IMGUI_DIR}/imgui.cpp"
    "${IMGUI_DIR}/imgui_draw.cpp"
    "${IMGUI_DIR}/imgui_tables.cpp"
    "${IMGUI_DIR}/imgui_widgets.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_dx12.cpp"
)
target_include_directories(imgui_dx12 PUBLIC
    "${IMGUI_DIR}"
    "${IMGUI_DIR}/backends"
)
target_link_libraries(imgui_dx12 PUBLIC SDL3::SDL3-static d3d12 dxgi)
if(MSVC)
    target_compile_options(imgui_dx12 PRIVATE /W0)
endif()

set(SH3_APP_SOURCES
    src/runtime/host_win64.cpp
    src/runtime/rt_core.cpp
    src/runtime/win32_kernel.cpp
    src/runtime/win32_user.cpp
    src/runtime/sh3de.rc
    src/input/dinput8_sdl3.cpp
    src/audio/dsound8_sdl3.cpp
    src/d3d12/d3d12_device.cpp
    src/d3d12/d3d12_resources.cpp
    src/d3d12/d3d12_shader.cpp
    src/d3d12/d3d12_draw.cpp
    src/d3d12/d3d12_upscaler.cpp
    src/d3d12/d3d12_raytracing.cpp
    src/d3d12/d3d12_aa.cpp
    src/game/game_hooks.cpp
    src/game/definitive_edition.cpp
    src/game/definitive_ui.cpp
)

find_program(DXC_EXECUTABLE dxc REQUIRED)
set(SH3_GEN_SHADER_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${SH3_GEN_SHADER_DIR}")

function(sh3_compile_cs_6_5 HLSL_REL VAR_NAME OUT_HDR_NAME)
    set(_in "${CMAKE_SOURCE_DIR}/${HLSL_REL}")
    set(_out "${SH3_GEN_SHADER_DIR}/${OUT_HDR_NAME}")
    add_custom_command(
        OUTPUT "${_out}"
        COMMAND "${DXC_EXECUTABLE}" -nologo -T cs_6_5 -E main -O3 -Vn ${VAR_NAME} -Fh "${_out}" "${_in}"
        DEPENDS "${_in}"
        COMMENT "DXC cs_6_5 ${HLSL_REL}"
    )
    list(APPEND SH3_GEN_SHADER_HEADERS "${_out}")
    set(SH3_GEN_SHADER_HEADERS "${SH3_GEN_SHADER_HEADERS}" PARENT_SCOPE)
endfunction()

set(SH3_GEN_SHADER_HEADERS)
sh3_compile_cs_6_5("src/d3d12/shaders/rt_trace_cs.hlsl" kRtTraceCsDxil "rt_trace_cs_dxil.h")
sh3_compile_cs_6_5("src/d3d12/shaders/rt_denoise_cs.hlsl" kRtDenoiseCsDxil "rt_denoise_cs_dxil.h")
sh3_compile_cs_6_5("src/d3d12/shaders/rt_composite_cs.hlsl" kRtCompositeCsDxil "rt_composite_cs_dxil.h")

set(SH3_ALL_PRESENT TRUE)
foreach(_src ${SH3_APP_SOURCES})
    if(NOT EXISTS "${CMAKE_SOURCE_DIR}/${_src}")
        set(SH3_ALL_PRESENT FALSE)
    endif()
endforeach()

if(SH3_ALL_PRESENT)
    add_executable(SH3Recomp WIN32 ${SH3_APP_SOURCES} ${SH3_GEN_SHADER_HEADERS})
    set_target_properties(SH3Recomp PROPERTIES OUTPUT_NAME "sh3de")
    target_include_directories(SH3Recomp PRIVATE
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/recomp/gen"
        "${SH3_GEN_SHADER_DIR}"
        "${CMAKE_SOURCE_DIR}/tools/deps/streamline/include"
        "${CMAKE_SOURCE_DIR}/tools/deps/FidelityFX-SDK/Kits/FidelityFX/api/include"
        "${CMAKE_SOURCE_DIR}/tools/deps/FidelityFX-SDK/Kits/FidelityFX/upscalers/include"
        "${CMAKE_SOURCE_DIR}/tools/deps/FidelityFX-SDK/Kits/FidelityFX/framegeneration/include"
    )
    target_link_libraries(SH3Recomp PRIVATE
        sh3_recomp
        SDL3::SDL3-static
        imgui_dx12
        d3d12ma
        d3d12
        dxgi
        d3dcompiler
        dxguid
        winmm
        user32
        ole32
        windowscodecs
        dbghelp
    )
    if(MSVC)
        target_compile_options(SH3Recomp PRIVATE /W3 /wd4244 /wd4267 /wd4996 /EHsc)
        target_link_options(SH3Recomp PRIVATE /STACK:16777216 /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
    endif()

    set(SL_RUNTIME_DIR "${CMAKE_SOURCE_DIR}/tools/deps/streamline/bin/x64")
    set(SL_RUNTIME_DLLS
        sl.interposer.dll
        sl.common.dll
        sl.dlss.dll
        sl.dlss_g.dll
        sl.reflex.dll
        sl.pcl.dll
        nvngx_dlss.dll
        nvngx_dlssg.dll
    )
    foreach(_dll ${SL_RUNTIME_DLLS})
        if(EXISTS "${SL_RUNTIME_DIR}/${_dll}")
            add_custom_command(TARGET SH3Recomp POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${SL_RUNTIME_DIR}/${_dll}"
                    "$<TARGET_FILE_DIR:SH3Recomp>/${_dll}"
            )
        endif()
    endforeach()

    set(FFX_RUNTIME_DIR "${CMAKE_SOURCE_DIR}/tools/deps/FidelityFX-SDK/Kits/FidelityFX/signedbin")
    set(FFX_RUNTIME_DLLS
        amd_fidelityfx_loader_dx12.dll
        amd_fidelityfx_upscaler_dx12.dll
        amd_fidelityfx_framegeneration_dx12.dll
    )
    foreach(_dll ${FFX_RUNTIME_DLLS})
        if(EXISTS "${FFX_RUNTIME_DIR}/${_dll}")
            add_custom_command(TARGET SH3Recomp POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${FFX_RUNTIME_DIR}/${_dll}"
                    "$<TARGET_FILE_DIR:SH3Recomp>/${_dll}"
            )
        endif()
    endforeach()
endif()
