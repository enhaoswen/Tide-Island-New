add_library(tide_config STATIC config.cpp)

target_include_directories(tide_config PUBLIC ${PROJECT_SOURCE_DIR}/src)

target_link_libraries(tide_config
        PUBLIC tide_utils
        PRIVATE tide_wminfo_detect
)

target_compile_options(tide_config PRIVATE -Wall -Wextra -Wpedantic -Werror)
