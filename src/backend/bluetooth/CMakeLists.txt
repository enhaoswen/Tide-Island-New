pkg_check_modules(BLUETOOTH_SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)

add_library(tide_bluetooth STATIC
        bluetooth.cpp
)

target_link_libraries(tide_bluetooth
        PUBLIC tide_utils tide_platform
        PRIVATE PkgConfig::BLUETOOTH_SYSTEMD
)

target_compile_options(tide_bluetooth PRIVATE -Wall -Wextra -Wpedantic -Werror)
