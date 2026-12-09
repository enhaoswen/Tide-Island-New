add_library(tide_sysinfo STATIC
        backlight.cpp
        pipewire.cpp
        power.cpp
        spectrum.cpp
        sysinfo.cpp
        usage.cpp
)

target_link_libraries(tide_sysinfo
        PUBLIC tide_utils
        PRIVATE tide_platform
        PkgConfig::PIPEWIRE
)

target_compile_options(tide_sysinfo PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TIDE_WITH_UPOWER)
    pkg_check_modules(SYSINFO_SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
    target_sources(tide_sysinfo PRIVATE upower.cpp)
    target_compile_definitions(tide_sysinfo PRIVATE TIDE_HAS_UPOWER)
    target_link_libraries(tide_sysinfo PRIVATE PkgConfig::SYSINFO_SYSTEMD)
endif()
