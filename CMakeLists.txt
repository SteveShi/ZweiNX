cmake_minimum_required(VERSION 3.20)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" _ZWEINX_VERSION LIMIT_COUNT 1)
string(STRIP "${_ZWEINX_VERSION}" _ZWEINX_VERSION)
project(ZweiNX VERSION ${_ZWEINX_VERSION} LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CheckIPOSupported)
check_ipo_supported(RESULT _ZWEINX_IPO_SUPPORTED OUTPUT _ZWEINX_IPO_ERROR)
if(_ZWEINX_IPO_SUPPORTED)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

option(ZWEINX_ENABLE_DEBUG "Enable Switch debug socket/log/perf telemetry" OFF)
option(ZWEINX_PROFILE_RECOMP "Enable sampled function-level recomp hotspot profiler" OFF)
if(ZWEINX_ENABLE_DEBUG OR ZWEINX_PROFILE_RECOMP)
    add_compile_definitions(ZWEINX_ENABLE_DEBUG=1)
endif()
if(ZWEINX_PROFILE_RECOMP)
    add_compile_definitions(ZWEINX_PROFILE_RECOMP=1)
endif()

find_package(PkgConfig REQUIRED)

if(NINTENDO_SWITCH)
    set(JPEG_INCLUDE_DIRS "$ENV{DEVKITPRO}/portlibs/switch/include")
    set(JPEG_LINK_TARGET "$ENV{DEVKITPRO}/portlibs/switch/lib/libjpeg.a")
    set(ENV{PKG_CONFIG_PATH} "$ENV{DEVKITPRO}/portlibs/switch/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswscale libswresample libavutil)
else()
    if(EXISTS "/opt/homebrew/opt/jpeg-turbo/lib/pkgconfig")
        set(ENV{PKG_CONFIG_PATH} "/opt/homebrew/opt/jpeg-turbo/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
    endif()
    if(EXISTS "/opt/homebrew/opt/sdl2-compat/lib/pkgconfig")
        set(ENV{PKG_CONFIG_PATH} "/opt/homebrew/opt/sdl2-compat/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
    endif()
    pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)
    pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswscale libswresample libavutil)
    set(JPEG_LINK_TARGET PkgConfig::JPEG)
endif()

add_library(zweinx_core STATIC
    src/packs/packs.cpp
    src/rhi/rhi_threaded.cpp
    src/runtime/codepage.cpp
    src/runtime/dsound_mixer.cpp
    src/runtime/guest_arena.cpp
    src/runtime/vfs.cpp
    src/runtime/video_player.cpp
    src/hle/d3d9_hle.cpp
    src/hle/win32_hle.cpp
)

target_include_directories(zweinx_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/extracted
    ${JPEG_INCLUDE_DIRS}
)

target_link_libraries(zweinx_core PUBLIC ${JPEG_LINK_TARGET} PkgConfig::FFMPEG)
if(NINTENDO_SWITCH)
    target_compile_options(zweinx_core PRIVATE -O3 -mtune=cortex-a57 -Wall -Wextra)
else()
    target_compile_options(zweinx_core PRIVATE -O3 -Wall -Wextra)
endif()

file(GLOB RECOMP_CHUNKS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/extracted/recomp/recomp_chunk_*.cpp")
if(RECOMP_CHUNKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/extracted/recomp/recomp_register.cpp")
    add_library(zweinx_recomp STATIC
        ${RECOMP_CHUNKS}
        "${CMAKE_CURRENT_SOURCE_DIR}/extracted/recomp/recomp_register.cpp"
    )
    target_include_directories(zweinx_recomp PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/extracted/recomp"
    )
    if(NINTENDO_SWITCH)
        target_compile_options(zweinx_recomp PRIVATE -O3 -mtune=cortex-a57 -fno-strict-aliasing -g0 -Wno-unused-label -Wno-unused-parameter)
        set_target_properties(zweinx_recomp PROPERTIES INTERPROCEDURAL_OPTIMIZATION FALSE)
    else()
        target_compile_options(zweinx_recomp PRIVATE -O3 -fno-strict-aliasing -g0 -Wno-unused-label -Wno-unused-parameter)
    endif()
endif()

if(NINTENDO_SWITCH)
    add_executable(ZweiNX
        src/main_switch.cpp
        src/rhi/rhi_deko3d.cpp
    )
    target_link_libraries(ZweiNX PRIVATE zweinx_core deko3d nx m)
    target_compile_options(ZweiNX PRIVATE -O3 -mtune=cortex-a57)
    target_link_options(ZweiNX PRIVATE -Wl,--wrap=abort)
    if(TARGET zweinx_recomp)
        target_link_libraries(ZweiNX PRIVATE zweinx_recomp)
        target_compile_definitions(ZweiNX PRIVATE ZWEINX_HAS_RECOMP=1)
    endif()
    target_include_directories(ZweiNX PRIVATE "$ENV{DEVKITPRO}/libnx/include")
else()
    set(_BUILTIN_SHADERS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_BUILTIN_SHADERS_DIR}/default_ui.vert"
        "${_BUILTIN_SHADERS_DIR}/default_ui.frag"
        "${_BUILTIN_SHADERS_DIR}/mesh_ff.frag"
        "${_BUILTIN_SHADERS_DIR}/quad_4uv.vert"
    )
    file(READ "${_BUILTIN_SHADERS_DIR}/default_ui.vert" _GLSL_DEFAULT_UI_VERT)
    file(READ "${_BUILTIN_SHADERS_DIR}/default_ui.frag" _GLSL_DEFAULT_UI_FRAG)
    file(READ "${_BUILTIN_SHADERS_DIR}/mesh_ff.frag" _GLSL_MESH_FF_FRAG)
    file(READ "${_BUILTIN_SHADERS_DIR}/quad_4uv.vert" _GLSL_QUAD_4UV_VERT)
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
    file(WRITE "${CMAKE_BINARY_DIR}/generated/builtin_shaders.hpp"
        "#pragma once\nnamespace zweinx::rhi::builtin_shaders {\n"
        "inline constexpr const char* kDefaultUiVert = R\"ZWEIGLSL(\n${_GLSL_DEFAULT_UI_VERT}\n)ZWEIGLSL\";\n"
        "inline constexpr const char* kDefaultUiFrag = R\"ZWEIGLSL(\n${_GLSL_DEFAULT_UI_FRAG}\n)ZWEIGLSL\";\n"
        "inline constexpr const char* kMeshFfFrag = R\"ZWEIGLSL(\n${_GLSL_MESH_FF_FRAG}\n)ZWEIGLSL\";\n"
        "inline constexpr const char* kQuad4UvVert = R\"ZWEIGLSL(\n${_GLSL_QUAD_4UV_VERT}\n)ZWEIGLSL\";\n"
        "} // namespace zweinx::rhi::builtin_shaders\n"
    )

    add_executable(zwei_phase1_tests tests/test_phase1.cpp)
    target_link_libraries(zwei_phase1_tests PRIVATE zweinx_core)

    add_executable(zwei_phase2_tests
        tests/test_phase2.cpp
        src/rhi/rhi_gl.cpp
    )
    target_include_directories(zwei_phase2_tests PRIVATE "${CMAKE_BINARY_DIR}/generated")
    target_link_libraries(zwei_phase2_tests PRIVATE zweinx_core PkgConfig::SDL2)
    if(APPLE)
        target_link_libraries(zwei_phase2_tests PRIVATE "-framework OpenGL")
    else()
        target_link_libraries(zwei_phase2_tests PRIVATE GL)
    endif()

    if(TARGET zweinx_recomp)
        add_executable(zwei_desktop
            src/main_desktop.cpp
            src/rhi/rhi_gl.cpp
        )
        target_include_directories(zwei_desktop PRIVATE "${CMAKE_BINARY_DIR}/generated")
        target_link_libraries(zwei_desktop PRIVATE zweinx_core zweinx_recomp PkgConfig::SDL2)
        if(APPLE)
            target_link_libraries(zwei_desktop PRIVATE "-framework OpenGL")
        else()
            target_link_libraries(zwei_desktop PRIVATE GL)
        endif()
    endif()
endif()
