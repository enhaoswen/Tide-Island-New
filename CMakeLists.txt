cmake_minimum_required(VERSION 3.25)

project(Tide-island VERSION 1.0 LANGUAGES C CXX)

include(GNUInstallDirs)
set(TIDE_INSTALL_RESOURCE_DIR "${CMAKE_INSTALL_FULL_DATADIR}/tide-island-new")

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(TIDE_BUILD_SETTINGS "Build the Qt Quick settings app" ON)
option(TIDE_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(TIDE_WITH_UPOWER "Read battery state from UPower, polling sysfs only when it is unavailable" ON)
if(TIDE_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
endif()

find_package(PkgConfig REQUIRED)

option(TIDE_BUILD_VULKAN "Also build tide-island-new-vulkan, which tide-island-new switches to on AMD and Intel GPUs" ON)

# sokol_gfx compiles one graphics API per binary, so each backend is its own executable.
set(TIDE_EXE_GLES tide-island-new)
set(TIDE_EXE_VULKAN tide-island-new-vulkan)

pkg_check_modules(WAYLAND_CLIENT REQUIRED wayland-client)
pkg_check_modules(HARFBUZZ REQUIRED harfbuzz)
pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon>=1.8)
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)

find_package(Freetype REQUIRED)

set(TIDE_SHADER_HEADER ${CMAKE_SOURCE_DIR}/src/graphics/shaders/basic.glsl.h)
find_program(SOKOL_SHDC sokol-shdc)
if(SOKOL_SHDC)
    add_custom_target(shaders
            COMMAND ${SOKOL_SHDC} -i src/graphics/shaders/basic.glsl -o src/graphics/shaders/basic.glsl.h -l glsl300es:spirv_vk
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
            COMMENT "Regenerating shader header with sokol-shdc")
endif()

pkg_check_modules(WAYLAND_EGL REQUIRED wayland-egl)
pkg_check_modules(GBM REQUIRED IMPORTED_TARGET gbm>=21.3)
find_package(OpenGL REQUIRED COMPONENTS EGL GLES3)

if(TIDE_BUILD_VULKAN)
    find_package(Vulkan)
    if(NOT Vulkan_FOUND)
        message(WARNING "Vulkan not found; building only ${TIDE_EXE_GLES}")
        set(TIDE_BUILD_VULKAN OFF)
    else()
        file(STRINGS ${TIDE_SHADER_HEADER} TIDE_HAS_SPIRV REGEX "SG_BACKEND_VULKAN")
        if(NOT TIDE_HAS_SPIRV)
            message(FATAL_ERROR "${TIDE_SHADER_HEADER} has no SPIR-V shaders. Install sokol-shdc and run "
                    "`cmake --build <build-dir> --target shaders`, or configure with -DTIDE_BUILD_VULKAN=OFF")
        endif()
    endif()
endif()
message(STATUS "Vulkan executable: ${TIDE_BUILD_VULKAN}")

option(TIDE_WITH_KWIN "Support KWin over D-Bus and PipeWire" ON)

add_subdirectory(src/lyricsmpris)
add_subdirectory(src/utils)
add_subdirectory(src/config)
add_subdirectory(src/backend)
add_subdirectory(src/backend/wminfo)
add_subdirectory(src/gpu)
add_subdirectory(src/graphics)
add_subdirectory(src/scene)
add_subdirectory(src/backend/sysinfo)
add_subdirectory(src/backend/wifi)
add_subdirectory(src/backend/bluetooth)

if(TIDE_BUILD_SETTINGS)
    add_subdirectory(settings)
endif()

set(SRC
        src/app/API.cpp
        src/app/main_loop.cpp
        src/app/island/island.cpp
        src/app/overview/overview.cpp
        src/app/overview/overview.hpp
        src/app/settings.cpp
        src/app/island/views/clock_view.cpp
        src/app/island/views/swipe_view.cpp
        src/app/island/views/lyrics_view.cpp
        src/app/island/views/widgets.cpp
        src/app/island/views/text_field.cpp
        src/app/island/views/text_field.hpp
        src/music/spotify_bridge.cpp
        src/command/command.cpp
        src/app/state_manager.cpp
        src/app/island/views/music_player.cpp
        src/app/island/views/sysinfo.cpp
        src/music/media.cpp
        src/app/island/views/custom_view.cpp
        src/app/island/views/control_center.cpp
        src/app/island/views/control_center.hpp
        src/app/island/views/cc_wifi.cpp
        src/app/island/views/cc_wifi.hpp
        src/app/island/views/cc_bt.cpp
        src/app/island/views/cc_bt.hpp
        src/app/app_launcher/launcher.cpp
        src/app/app_launcher/launcher.hpp
)

add_library(tide_app STATIC ${SRC})

target_compile_definitions(tide_app PRIVATE TIDE_RESOURCE_DIR="${TIDE_INSTALL_RESOURCE_DIR}")

target_include_directories(tide_app PRIVATE
        src/
        third_party/
        third_party/wayland/
        ${WAYLAND_CLIENT_INCLUDE_DIRS}
        ${HARFBUZZ_INCLUDE_DIRS}
)

target_link_libraries(tide_app PUBLIC
        ${WAYLAND_CLIENT_LIBRARIES}
        ${HARFBUZZ_LIBRARIES}
        PkgConfig::FONTCONFIG
        Freetype::Freetype
        lyricsmpris_glaze
        LyricsMpris::LyricsMpris
        tide_utils
        tide_config
        tide_platform
        tide_wminfo
        tide_gpu_common
        tide_gfx
        tide_scene
        tide_sysinfo
        tide_wifi
        tide_bluetooth
)

target_compile_options(tide_app PRIVATE
        -Wall -Wextra -Wpedantic -Werror
        $<$<COMPILE_LANGUAGE:CXX>:-Wno-deprecated-enum-enum-conversion>
        -Wno-unused-but-set-variable
)

function(tide_add_executable name gpu_library)
    add_executable(${name} src/app/main.cpp)
    target_include_directories(${name} PRIVATE src/ third_party/)
    target_link_libraries(${name} PRIVATE ${gpu_library} tide_app)
    target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic -Werror)
endfunction()

tide_add_executable(${TIDE_EXE_GLES} tide_gpu_gles)
if(TIDE_BUILD_VULKAN)
    tide_add_executable(${TIDE_EXE_VULKAN} tide_gpu_vulkan)
endif()

install(TARGETS ${TIDE_EXE_GLES} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(TIDE_BUILD_VULKAN)
    install(TARGETS ${TIDE_EXE_VULKAN} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

install(DIRECTORY resource/ DESTINATION ${CMAKE_INSTALL_DATADIR}/tide-island-new)
install(FILES integrations/spicetify/tide-island.js DESTINATION ${CMAKE_INSTALL_DATADIR}/tide-island-new/spicetify)
install(PROGRAMS scripts/spotify-setup.py DESTINATION ${CMAKE_INSTALL_BINDIR} RENAME tide-island-new-spotify-setup)
install(FILES tide-island-new.service DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/user)

# KWin before 6.8 lets a program stream windows only if a .desktop file with its path asks for it.
if(TIDE_WITH_KWIN)
    set(TIDE_EXES ${TIDE_EXE_GLES})
    if(TIDE_BUILD_VULKAN)
        list(APPEND TIDE_EXES ${TIDE_EXE_VULKAN})
    endif()
    foreach(name IN LISTS TIDE_EXES)
        configure_file(tide-island-new.desktop.in ${name}.desktop @ONLY)
        install(FILES ${CMAKE_CURRENT_BINARY_DIR}/${name}.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    endforeach()
endif()
