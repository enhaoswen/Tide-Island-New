# Compositor detection and the support probe, without any backend: the settings app links only this.
add_library(tide_wminfo_detect STATIC
        detect.cpp
        probe.cpp
)

target_include_directories(tide_wminfo_detect
        PUBLIC ${PROJECT_SOURCE_DIR}/src
        PRIVATE ${WAYLAND_CLIENT_INCLUDE_DIRS}
)

target_link_libraries(tide_wminfo_detect
        PUBLIC tide_utils
        PRIVATE ${WAYLAND_CLIENT_LIBRARIES}
)

target_compile_options(tide_wminfo_detect PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TIDE_WITH_KWIN)
    target_compile_definitions(tide_wminfo_detect PRIVATE TIDE_HAS_KWIN)
endif()

add_library(tide_wminfo STATIC
        capture.cpp
        detail.cpp
        downscale.cpp
        ext_workspace.cpp
        hyprland.cpp
        niri.cpp
        sway.cpp
        wminfo.cpp
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-foreign-toplevel-list-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-image-capture-source-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-image-copy-capture-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-workspace-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/linux-dmabuf-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/xdg-output-unstable-v1-protocol.c
)

target_include_directories(tide_wminfo
        PUBLIC ${PROJECT_SOURCE_DIR}/src
        PRIVATE ${PROJECT_SOURCE_DIR}/third_party/wayland
        ${WAYLAND_CLIENT_INCLUDE_DIRS}
)

target_link_libraries(tide_wminfo
        PUBLIC tide_utils tide_wminfo_detect
        PRIVATE tide_platform ${WAYLAND_CLIENT_LIBRARIES}
)

target_compile_options(tide_wminfo PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TIDE_WITH_KWIN)
    target_sources(tide_wminfo PRIVATE
            kwin.cpp
            kwin_capture.cpp
            ${PROJECT_SOURCE_DIR}/third_party/wayland/zkde-screencast-unstable-v1-protocol.c
    )
    target_compile_definitions(tide_wminfo PRIVATE TIDE_HAS_KWIN)
    target_link_libraries(tide_wminfo PRIVATE PkgConfig::SYSTEMD PkgConfig::PIPEWIRE)
endif()

# Per-pixel loops: unusably slow without optimization.
set_source_files_properties(downscale.cpp PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
