@echo off
cd /d "%~dp0"
echo ==================================================
echo   Screen Replay Buffer Clipper (C++17) - Builder
echo ==================================================
echo.

where cl >nul 2>nul
if %errorlevel%==0 (
    echo [INFO] Found MSVC cl.exe. Building screen_clipper.exe ...
    cl /std:c++17 /O2 /EHsc /utf-8 main.cpp /Fe:screen_clipper.exe ^
        /link /SUBSYSTEM:WINDOWS gdi32.lib gdiplus.lib user32.lib comctl32.lib ole32.lib winmm.lib
    if %errorlevel% neq 0 (
        echo [ERROR] MSVC build failed.
        pause
        exit /b 1
    )
    goto :done
)

where g++ >nul 2>nul
if %errorlevel%==0 (
    echo [INFO] Found MinGW-w64 g++.exe. Building screen_clipper.exe ...
    g++ -std=c++17 -O2 -Wall -Wextra -mwindows -static-libgcc -static-libstdc++ ^
        main.cpp -o screen_clipper.exe ^
        -lgdi32 -lgdiplus -luser32 -lcomctl32 -lole32 -lwinmm
    if %errorlevel% neq 0 (
        echo [ERROR] MinGW build failed.
        pause
        exit /b 1
    )
    goto :done
)

echo [ERROR] Neither MSVC (cl.exe) nor MinGW-w64 (g++.exe) was found in PATH.
echo.
echo Install ONE of the following on Windows:
echo   1. Visual Studio Build Tools ("Desktop development with C++")
echo      and run this script from "Developer Command Prompt for VS", OR
echo   2. MinGW-w64 (e.g. via MSYS2 or https://winlibs.com/) and add bin\ to PATH.
echo.
pause
exit /b 1

:done
echo.
echo [DONE] Built screen_clipper.exe successfully!
echo Double-click screen_clipper.exe to launch.
echo   - Capture clip to memory : Win + F10
echo   - Toggle menu / viewer   : Ctrl + Z  (overlaps with Undo)
echo.
pause
