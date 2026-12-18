cmake_minimum_required(VERSION 3.20)

project(LiveWallpaper VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 应用图标资源：assets/ui/app.ico 同时作为窗口/托盘图标（运行时加载）和 exe 资源图标（嵌入）
file(TO_CMAKE_PATH "${CMAKE_SOURCE_DIR}/assets/ui/app.ico" APP_ICON_PATH)
configure_file("${CMAKE_SOURCE_DIR}/resources/app.rc.in"
               "${CMAKE_BINARY_DIR}/app_icon.rc" @ONLY)

set(WEBVIEW2_ROOT "${CMAKE_SOURCE_DIR}/third_party/webview2")
set(WEBVIEW2_INCLUDE_DIR "${WEBVIEW2_ROOT}/build/native/include")
set(WEBVIEW2_STATIC_LIB "${WEBVIEW2_ROOT}/build/native/x64/WebView2LoaderStatic.lib")
if(NOT EXISTS "${WEBVIEW2_INCLUDE_DIR}/WebView2.h" OR NOT EXISTS "${WEBVIEW2_STATIC_LIB}")
    message(FATAL_ERROR "未找到 WebView2 SDK，请先运行 scripts/fetch_webview2.ps1（build.bat 会自动下载）")
endif()

add_executable(LiveWallpaper WIN32
    "${CMAKE_BINARY_DIR}/app_icon.rc"
    src/main.cpp
    src/common/log.cpp
    src/common/json.cpp
    src/core/app.cpp
    src/core/pause_state.cpp
    src/core/property_store.cpp
    src/core/wallpaper_package.cpp
    src/host/audio_bus.cpp
    src/host/desktop_layer.cpp
    src/host/input_router.cpp
    src/host/render_host.cpp
    src/host/system_bus.cpp
    src/players/player_registry.cpp
    src/players/remote_player.cpp
    src/player_host/player_host.cpp
    src/players/web/web_player.cpp
    src/players/video/video_player.cpp
    src/players/image/picture_player.cpp
)

# 把 mpv 随程序分发到输出目录（third_party/mpv 由 scripts/fetch_mpv.ps1 下载，不入库；
# 缺失时跳过，VideoPlayer 会在运行时日志提示未找到 mpv 并回退演示动画）
# 只复制运行必需的文件：mpv.exe 与随包分发的 d3dcompiler_43.dll
set(MPV_DIR "${CMAKE_SOURCE_DIR}/third_party/mpv")
if(EXISTS "${MPV_DIR}/mpv.exe")
    add_custom_target(copy_mpv ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/bin/mpv"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${MPV_DIR}/mpv.exe"
            "${CMAKE_BINARY_DIR}/bin/mpv/mpv.exe"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${MPV_DIR}/d3dcompiler_43.dll"
            "${CMAKE_BINARY_DIR}/bin/mpv/d3dcompiler_43.dll"
        COMMENT "复制 mpv 到输出目录"
    )
    add_dependencies(LiveWallpaper copy_mpv)
endif()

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
    dwmapi
    ole32
    uuid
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

# 把壁纸资源复制到输出目录（assets/default_wallpapers/** 下的视频不入库，存在则一起复制）
add_custom_target(copy_assets ALL
    # 用 copy_directory_if_different：内容未变的文件不重写（保留 mtime），
    # 避免每次构建都让壁纸包缩略图缓存键失效而重新截图
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
        "${CMAKE_SOURCE_DIR}/assets"
        "${CMAKE_BINARY_DIR}/bin/assets"
    COMMENT "复制壁纸资源到输出目录"
)
add_dependencies(LiveWallpaper copy_assets)

# ----------------------------------------------------------------------------
# MSLiveWallpaper：独立 UI 原型进程（Win32 窗口 + WebView2 界面 + 托盘/右键菜单）
#   assets/ui 由上面的 copy_assets 一并复制到 build/bin/assets/ui
# ----------------------------------------------------------------------------
add_executable(MSLiveWallpaper WIN32
    "${CMAKE_BINARY_DIR}/app_icon.rc"
    src/ui_app/main.cpp
    src/ui_app/ui_app.cpp
    src/ui_app/store.cpp
    src/ui_app/thumbnail.cpp
    src/ui_app/core_client.cpp
    src/ui_app/autostart.cpp
    src/common/log.cpp
    src/common/json.cpp
    src/core/wallpaper_package.cpp
)
target_include_directories(MSLiveWallpaper PRIVATE
    src
    "${WEBVIEW2_INCLUDE_DIR}"
)
target_compile_definitions(MSLiveWallpaper PRIVATE UNICODE _UNICODE NOMINMAX)
if(MSVC)
    target_compile_options(MSLiveWallpaper PRIVATE /utf-8 /W4 /permissive-)
endif()
target_link_libraries(MSLiveWallpaper PRIVATE
    user32
    gdi32
    ole32
    oleaut32
    uuid
    shell32
    shlwapi
    windowscodecs
    dwmapi
    advapi32
    version
    "${WEBVIEW2_STATIC_LIB}"
)
set_target_properties(MSLiveWallpaper PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
add_dependencies(MSLiveWallpaper copy_assets)
