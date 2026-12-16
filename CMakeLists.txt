cmake_minimum_required(VERSION 3.20)
project(ZweiNX VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)

if(NINTENDO_SWITCH)
    set(JPEG_INCLUDE_DIRS "$ENV{DEVKITPRO}/portlibs/switch/include")
    set(JPEG_LINK_TARGET "$ENV{DEVKITPRO}/portlibs/switch/lib/libjpeg.a")
else()
    if(EXISTS "/opt/homebrew/opt/jpeg-turbo/lib/pkgconfig")
        set(ENV{PKG_CONFIG_PATH} "/opt/homebrew/opt/jpeg-turbo/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
    endif()
    if(EXISTS "/opt/homebrew/opt/sdl2-compat/lib/pkgconfig")
        set(ENV{PKG_CONFIG_PATH} "/opt/homebrew/opt/sdl2-compat/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
    endif()
    pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)
    pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
    set(JPEG_LINK_TARGET PkgConfig::JPEG)
endif()

add_library(zweinx_core STATIC
    src/packs/packs.cpp
    src/runtime/guest_arena.cpp
    src/runtime/vfs.cpp
    src/hle/d3d9_hle.cpp
    src/hle/win32_hle.cpp
)

target_include_directories(zweinx_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${JPEG_INCLUDE_DIRS}
)

target_link_libraries(zweinx_core PUBLIC ${JPEG_LINK_TARGET})
target_compile_options(zweinx_core PRIVATE -Wall -Wextra)

if(NINTENDO_SWITCH)
    add_executable(ZweiNX
        src/main_switch.cpp
        src/rhi/rhi_deko3d.cpp
    )
    target_link_libraries(ZweiNX PRIVATE zweinx_core deko3d nx m)
    target_include_directories(ZweiNX PRIVATE "$ENV{DEVKITPRO}/libnx/include")
else()
    add_executable(zwei_phase1_tests tests/test_phase1.cpp)
    target_link_libraries(zwei_phase1_tests PRIVATE zweinx_core)

    add_executable(zwei_phase2_tests
        tests/test_phase2.cpp
        src/rhi/rhi_gl.cpp
    )
    target_link_libraries(zwei_phase2_tests PRIVATE zweinx_core PkgConfig::SDL2)
    if(APPLE)
        target_link_libraries(zwei_phase2_tests PRIVATE "-framework OpenGL")
    else()
        target_link_libraries(zwei_phase2_tests PRIVATE GL)
    endif()
endif()
