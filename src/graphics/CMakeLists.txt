add_library(tide_gfx STATIC
        cover_cache.cpp
        image.cpp
        renderer.cpp
        svg.cpp
        text.cpp
        texture.cpp
)

target_include_directories(tide_gfx
        PRIVATE ${PROJECT_SOURCE_DIR}/third_party
        ${HARFBUZZ_INCLUDE_DIRS}
)

target_link_libraries(tide_gfx
        PUBLIC tide_utils
        PRIVATE tide_platform
        ${HARFBUZZ_LIBRARIES}
        PkgConfig::FONTCONFIG
        Freetype::Freetype
)

target_compile_options(tide_gfx PRIVATE -Wall -Wextra -Wpedantic -Werror)

# Per-pixel loops: unusably slow without optimization.
set_source_files_properties(image.cpp svg.cpp PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
