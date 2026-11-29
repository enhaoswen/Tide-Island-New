add_library(tide_platform STATIC
        config.cpp
        gpu_select.cpp
        timer.cpp
        wayland.cpp
        ${PROJECT_SOURCE_DIR}/third_party/wayland/wlr-layer-shell-unstable-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/xdg-shell-client-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/fractional-scale-v1-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/viewporter-protocol.c
        ${PROJECT_SOURCE_DIR}/third_party/wayland/ext-background-effect-v1-protocol.c
)

target_compile_definitions(tide_platform PRIVATE
        TIDE_EXE_GLES="${TIDE_EXE_GLES}"
        TIDE_EXE_VULKAN="${TIDE_EXE_VULKAN}"
)

target_include_directories(tide_platform
        PUBLIC ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/third_party
        PRIVATE ${PROJECT_SOURCE_DIR}/third_party/wayland
        ${WAYLAND_CLIENT_INCLUDE_DIRS}
)

target_link_libraries(tide_platform
        PUBLIC tide_utils
        PRIVATE ${WAYLAND_CLIENT_LIBRARIES}
)

target_compile_options(tide_platform PRIVATE -Wall -Wextra -Wpedantic -Werror)

# The graphics-API half: sokol's implementation plus the matching GpuSurface. Each
# executable links exactly one of these.
add_library(tide_gpu_gles OBJECT
        egl_vendor.cpp
        gpu_surface_egl.cpp
        ${PROJECT_SOURCE_DIR}/src/graphics/sokol_impl.cpp
)
target_compile_definitions(tide_gpu_gles PRIVATE SOKOL_GLES3)
target_include_directories(tide_gpu_gles PRIVATE ${WAYLAND_CLIENT_INCLUDE_DIRS} ${WAYLAND_EGL_INCLUDE_DIRS})
target_link_libraries(tide_gpu_gles PUBLIC
        tide_platform
        ${WAYLAND_CLIENT_LIBRARIES}
        ${WAYLAND_EGL_LIBRARIES}
        OpenGL::GLES3
        OpenGL::EGL
)
target_compile_options(tide_gpu_gles PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TIDE_BUILD_VULKAN)
    add_library(tide_gpu_vulkan OBJECT
            gpu_surface_vulkan.cpp
            ${PROJECT_SOURCE_DIR}/src/graphics/sokol_impl.cpp
    )
    target_compile_definitions(tide_gpu_vulkan PRIVATE SOKOL_VULKAN)
    target_include_directories(tide_gpu_vulkan PRIVATE ${WAYLAND_CLIENT_INCLUDE_DIRS})
    target_link_libraries(tide_gpu_vulkan PUBLIC
            tide_platform
            ${WAYLAND_CLIENT_LIBRARIES}
            Vulkan::Vulkan
    )
    target_compile_options(tide_gpu_vulkan PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
