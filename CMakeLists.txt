cmake_minimum_required(VERSION 3.20)

project(LiveWallpaper VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(WEBVIEW2_ROOT "${CMAKE_SOURCE_DIR}/third_party/webview2")
set(WEBVIEW2_INCLUDE_DIR "${WEBVIEW2_ROOT}/build/native/include")
set(WEBVIEW2_STATIC_LIB "${WEBVIEW2_ROOT}/build/native/x64/WebView2LoaderStatic.lib")
if(NOT EXISTS "${WEBVIEW2_INCLUDE_DIR}/WebView2.h" OR NOT EXISTS "${WEBVIEW2_STATIC_LIB}")
    message(FATAL_ERROR "未找到 WebView2 SDK，请先运行 scripts/fetch_webview2.ps1（build.bat 会自动下载）")
endif()

add_executable(LiveWallpaper WIN32
    src/main.cpp
    src/common/log.cpp
    src/core/app.cpp
    src/host/desktop_layer.cpp
    src/host/render_host.cpp
    src/players/web/web_player.cpp
)

target_include_directories(LiveWallpaper PRIVATE
    src
    "${WEBVIEW2_INCLUDE_DIR}"
)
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
    version
    shlwapi
    advapi32
    shell32
    "${WEBVIEW2_STATIC_LIB}"
)

set_target_properties(LiveWallpaper PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# 把壁纸资源复制到输出目录（assets/wallpapers/** 下的视频不入库，存在则一起复制）
add_custom_target(copy_assets ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/assets"
        "${CMAKE_BINARY_DIR}/bin/assets"
    COMMENT "复制壁纸资源到输出目录"
)
add_dependencies(LiveWallpaper copy_assets)
