option(TIDE_WITH_IWD "Also drive Wi-Fi through iwd when NetworkManager is not running" ON)

add_library(tide_wifi STATIC
        detail.cpp
        nm.cpp
        wifi.cpp
)

target_link_libraries(tide_wifi
        PUBLIC tide_utils tide_platform
        PRIVATE PkgConfig::SYSTEMD
)

target_compile_options(tide_wifi PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TIDE_WITH_IWD)
    target_sources(tide_wifi PRIVATE iwd.cpp)
    target_compile_definitions(tide_wifi PRIVATE TIDE_HAS_IWD)
endif()
