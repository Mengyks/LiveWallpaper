@echo off
call "D:\environment\VS2022BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
if not exist build mkdir build
cl /nologo /EHsc /Z7 /std:c++20 /utf-8 /DUNICODE /D_UNICODE /Fo:build\ /Fe:build\main.exe Win32Study\Module2\main.cpp user32.lib gdi32.lib /link /SUBSYSTEM:WINDOWS
