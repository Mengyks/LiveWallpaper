cmake_minimum_required(VERSION 3.20)

project(LiveWallpaper VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(LiveWallpaper WIN32
    src/main.cpp
    src/common/log.cpp
    src/core/app.cpp
    src/host/desktop_layer.cpp
    src/host/render_host.cpp
)

target_include_directories(LiveWallpaper PRIVATE src)
target_compile_definitions(LiveWallpaper PRIVATE UNICODE _UNICODE NOMINMAX)

if(MSVC)
    target_compile_options(LiveWallpaper PRIVATE /utf-8 /W4 /permissive-)
endif()

target_link_libraries(LiveWallpaper PRIVATE
    user32
    gdi32
    d3d11
    dxgi
    dcomp
    ole32
    wtsapi32
)

set_target_properties(LiveWallpaper PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
