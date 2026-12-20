add_library(tide_bluetooth STATIC
        bluetooth.cpp
)

target_link_libraries(tide_bluetooth
        PUBLIC tide_utils tide_platform
        PRIVATE PkgConfig::SYSTEMD
)

target_compile_options(tide_bluetooth PRIVATE -Wall -Wextra -Wpedantic -Werror)
