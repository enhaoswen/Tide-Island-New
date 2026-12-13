add_library(tide_wminfo STATIC
        capture.cpp
        detail.cpp
        detect.cpp
        ext_workspace.cpp
        hyprland.cpp
        niri.cpp
        sway.cpp
        wminfo.cpp
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-foreign-toplevel-list-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-image-capture-source-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-image-copy-capture-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-workspace-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/xdg-output-unstable-v1-protocol.c
)

target_include_directories(tide_wminfo
        PUBLIC ${PROJECT_SOURCE_DIR}/src
        PRIVATE ${PROJECT_SOURCE_DIR}/third_party/wayland
        ${WAYLAND_CLIENT_INCLUDE_DIRS}
)

target_link_libraries(tide_wminfo
        PUBLIC tide_utils
        PRIVATE tide_platform ${WAYLAND_CLIENT_LIBRARIES}
)

target_compile_options(tide_wminfo PRIVATE -Wall -Wextra -Wpedantic -Werror)

option(TIDE_WITH_KWIN "Read KWin virtual desktops over D-Bus" ON)
if(TIDE_WITH_KWIN)
    pkg_check_modules(WMINFO_SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
    target_sources(tide_wminfo PRIVATE kwin.cpp)
    target_compile_definitions(tide_wminfo PRIVATE TIDE_HAS_KWIN)
    target_link_libraries(tide_wminfo PRIVATE PkgConfig::WMINFO_SYSTEMD)
endif()
