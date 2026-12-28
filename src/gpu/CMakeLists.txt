# Code shared by both graphics backends.
add_library(tide_gpu_common STATIC
        driver_memory.cpp
        driver_probe.cpp
        gpu_select.cpp
)

target_compile_definitions(tide_gpu_common PRIVATE
        TIDE_EXE_GLES="${TIDE_EXE_GLES}"
        TIDE_EXE_VULKAN="${TIDE_EXE_VULKAN}"
)

target_include_directories(tide_gpu_common PUBLIC
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/third_party
)

target_include_directories(tide_gpu_common PRIVATE ${WAYLAND_CLIENT_INCLUDE_DIRS})

target_link_libraries(tide_gpu_common PUBLIC tide_utils)

target_compile_options(tide_gpu_common PRIVATE -Wall -Wextra -Wpedantic -Werror)

add_library(tide_gpu_gles OBJECT
        dmabuf_egl.cpp
        egl_vendor.cpp
        gpu_surface_egl.cpp
        ${PROJECT_SOURCE_DIR}/src/graphics/sokol_impl.cpp
)
target_compile_definitions(tide_gpu_gles PRIVATE SOKOL_GLES3)
target_include_directories(tide_gpu_gles PRIVATE ${WAYLAND_CLIENT_INCLUDE_DIRS} ${WAYLAND_EGL_INCLUDE_DIRS})
target_link_libraries(tide_gpu_gles PUBLIC
        tide_gpu_common
        tide_platform
        ${WAYLAND_CLIENT_LIBRARIES}
        ${WAYLAND_EGL_LIBRARIES}
        OpenGL::GLES3
        OpenGL::EGL
        PkgConfig::GBM
)
target_compile_options(tide_gpu_gles PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TIDE_BUILD_VULKAN)
    add_library(tide_gpu_vulkan OBJECT
            dmabuf_vulkan.cpp
            gpu_surface_vulkan.cpp
            ${PROJECT_SOURCE_DIR}/src/graphics/sokol_impl.cpp
    )
    target_compile_definitions(tide_gpu_vulkan PRIVATE SOKOL_VULKAN)
    target_include_directories(tide_gpu_vulkan PRIVATE ${WAYLAND_CLIENT_INCLUDE_DIRS})
    target_link_libraries(tide_gpu_vulkan PUBLIC
            tide_gpu_common
            tide_platform
            ${WAYLAND_CLIENT_LIBRARIES}
            Vulkan::Vulkan
    )
    target_compile_options(tide_gpu_vulkan PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
