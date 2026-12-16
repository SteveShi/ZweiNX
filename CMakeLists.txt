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
    target_compile_options(zweinx_recomp PRIVATE -O1 -g0 -Wno-unused-label -Wno-unused-parameter)
endif()

if(NINTENDO_SWITCH)
    add_executable(ZweiNX
        src/main_switch.cpp
        src/rhi/rhi_deko3d.cpp
    )
    target_link_libraries(ZweiNX PRIVATE zweinx_core deko3d nx m)
    target_link_options(ZweiNX PRIVATE -Wl,--wrap=abort)
    if(TARGET zweinx_recomp)
        target_link_libraries(ZweiNX PRIVATE zweinx_recomp)
        target_compile_definitions(ZweiNX PRIVATE ZWEINX_HAS_RECOMP=1)
    endif()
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

    if(TARGET zweinx_recomp)
        add_executable(zwei_desktop
            src/main_desktop.cpp
            src/rhi/rhi_gl.cpp
        )
        target_link_libraries(zwei_desktop PRIVATE zweinx_core zweinx_recomp PkgConfig::SDL2)
        if(APPLE)
            target_link_libraries(zwei_desktop PRIVATE "-framework OpenGL")
        else()
            target_link_libraries(zwei_desktop PRIVATE GL)
        endif()
    endif()
endif()
