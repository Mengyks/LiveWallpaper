@echo off
setlocal
cd /d "%~dp0"

rem 工具链路径：可用环境变量 LWP_VS_DIR 覆盖（指向 VS / Build Tools 安装根目录）
if not defined LWP_VS_DIR set "LWP_VS_DIR=D:\environment\VS2022BuildTools"
set "VCVARS_BAT=%LWP_VS_DIR%\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS_BAT%" (
  for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "LWP_VS_DIR=%%i"
  set "VCVARS_BAT=%LWP_VS_DIR%\VC\Auxiliary\Build\vcvars64.bat"
)
if not exist "%VCVARS_BAT%" (
  echo [build] 找不到 vcvars64.bat，请安装 VS 2022 Build Tools 或设置 LWP_VS_DIR
  exit /b 1
)
call "%VCVARS_BAT%" >nul

rem VS 自带的 CMake 与 Ninja 不在默认 PATH 里，手动补上
set "VS_CMAKE_DIR=%LWP_VS_DIR%\Common7\IDE\CommonExtensions\Microsoft\CMake"
if exist "%VS_CMAKE_DIR%\CMake\bin\cmake.exe" set "PATH=%VS_CMAKE_DIR%\CMake\bin;%PATH%"
if exist "%VS_CMAKE_DIR%\Ninja\ninja.exe" set "PATH=%VS_CMAKE_DIR%\Ninja;%PATH%"

where cmake >nul 2>nul || (echo [build] 找不到 cmake & exit /b 1)
where ninja >nul 2>nul || (echo [build] 找不到 ninja & exit /b 1)

if not exist "third_party\webview2\build\native\include\WebView2.h" (
  echo [build] 未找到 WebView2 SDK，正在下载...
  powershell -NoProfile -ExecutionPolicy Bypass -File "scripts\fetch_webview2.ps1"
  if errorlevel 1 exit /b 1
)

rem mpv 为视频（mpv）播放器后端，缺失时仅提示并继续构建（运行时视频包会回退演示动画）
if not exist "third_party\mpv\mpv.exe" (
  echo [build] 未找到 mpv，正在下载...
  powershell -NoProfile -ExecutionPolicy Bypass -File "scripts\fetch_mpv.ps1"
  if errorlevel 1 echo [build] 下载 mpv 失败：mpv 视频壁纸不可用，继续构建...
)

if not exist build mkdir build
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
if errorlevel 1 exit /b 1
cmake --build build
exit /b %errorlevel%
