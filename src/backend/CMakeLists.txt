find_package(Threads REQUIRED)

add_library(tide_platform STATIC
        app_info.cpp
        ipc.cpp
        timer.cpp
        wayland.cpp
        worker.cpp
        effects/compositor_effects.cpp
        effects/hyprland.cpp
        effects/swayfx.cpp
        shortcuts/hyprland.cpp
        shortcuts/shortcuts.cpp
        shortcuts/sway.cpp
        ${PROJECT_SOURCE_DIR}/third_party/wayland/wlr-layer-shell-unstable-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/xdg-shell-client-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/fractional-scale-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/viewporter-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-background-effect-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/text-input-unstable-v3-protocol.c
        control.cpp
)

target_include_directories(tide_platform
        PUBLIC ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/third_party
        PRIVATE ${PROJECT_SOURCE_DIR}/third_party/wayland
        ${WAYLAND_CLIENT_INCLUDE_DIRS}
)

target_link_libraries(tide_platform
        PUBLIC tide_utils
        PRIVATE tide_wminfo_detect ${WAYLAND_CLIENT_LIBRARIES} PkgConfig::XKBCOMMON Threads::Threads
)

target_compile_options(tide_platform PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TIDE_WITH_KWIN)
    target_sources(tide_platform PRIVATE shortcuts/kwin.cpp)
    target_compile_definitions(tide_platform PRIVATE TIDE_HAS_KWIN)
    target_link_libraries(tide_platform PRIVATE PkgConfig::SYSTEMD)
endif()
