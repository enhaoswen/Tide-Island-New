add_library(tide_wminfo STATIC
        capture.cpp
        detect.cpp
        hyprland.cpp
        niri.cpp
        wminfo.cpp
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-foreign-toplevel-list-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-image-capture-source-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-image-copy-capture-v1-protocol.c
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
