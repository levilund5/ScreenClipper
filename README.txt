SCREEN REPLAY BUFFER CLIPPER (Native Windows C++17)
===================================================

A tiny, fast, zero-dependency native Windows desktop app built with Win32 +
GDI/GDI+ only (no OpenCV, no FFmpeg, no Qt, no Python needed at runtime).

Keeps the last 30 seconds to 5 minutes of your screen in RAM as JPEG-compressed
frames encoded directly in memory via GDI+ IStream — zero disk writes!


HOTKEYS (Windows defaults)
--------------------------
  Capture clip to memory  : Windows + F10
  Toggle menu / viewer    : Ctrl + Z
  Pause / Resume capture  : 5  (only while the menu window is active)

  (macOS port note: Command + F10 / Command + Z with Screen Recording &
   Accessibility permissions enabled.)


IMPORTANT NOTE ABOUT CTRL+Z (UNDO CONFLICT)
-------------------------------------------
Because Ctrl+Z is the standard UNDO shortcut in almost every Windows app,
pressing Undo will also toggle this menu!

To avoid that conflict, edit these two lines near the top of main.cpp and
rebuild screen_clipper.exe:

  // Example A: Ctrl + Shift + Z
  constexpr UINT MENU_HOTKEY_MODS = MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT;
  constexpr UINT MENU_HOTKEY_VK   = 'Z';

  // Example B: F9
  constexpr UINT MENU_HOTKEY_MODS = MOD_NOREPEAT;
  constexpr UINT MENU_HOTKEY_VK   = VK_F9;


HOW TO GET screen_clipper.exe VIA GITHUB ACTIONS (NO COMPILER NEEDED)
---------------------------------------------------------------------
1. Create a new repository on GitHub (e.g. "screen-clipper").
2. Extract this zip and upload ALL files to the repository root — make sure
   the hidden `.github/workflows/build-windows.yml` folder/file is included.
   (Using git CLI:
      git init
      git add .
      git commit -m "Add screen clipper"
      git branch -M main
      git remote add origin https://github.com/<you>/<repo>.git
      git push -u origin main
   )
3. Open your repository on GitHub and click the "Actions" tab.
4. Click the latest "Build Windows Executable" workflow run (or trigger it
   manually with "Run workflow").
5. Once it finishes with a green checkmark, scroll to "Artifacts" at the bottom
   of the run page and download "screen-clipper-windows" to get your
   standalone `screen_clipper.exe`.


HOW TO BUILD LOCALLY ON WINDOWS
-------------------------------
Option 1 — Double-click build_windows.bat
  Auto-detects either:
    - MSVC (cl.exe): open "Developer Command Prompt for VS", cd to this folder,
      and run build_windows.bat.
    - MinGW-w64 (g++.exe in PATH): double-click build_windows.bat directly.
  Produces a single standalone screen_clipper.exe.

Option 2 — CMake
  mkdir build && cd build
  cmake ..
  cmake --build . --config Release


FEATURES
--------
  - Non-intrusive corner toast popup ("Clipped! (2:00)") in the bottom-right
    above the taskbar using WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE
    | WS_EX_TRANSPARENT | WS_EX_LAYERED — never steals focus or tabs you out of
    games/apps, lets clicks pass through, and auto-hides after 2.5 seconds.
  - Pause/Resume capture to save RAM: press 5 (top-row or numpad) while the
    menu is focused, or click "Pause Capture (5)". Pausing stops capture and
    immediately clears the rolling replay buffer while keeping already-saved
    clips intact so you can still watch or delete them.
  - Rolling JPEG frame buffer in RAM (no disk writes, no MP4 files saved).
  - Scrollable duration control (0:30 to 5:00 in 15s steps) via mouse wheel
    anywhere over the window or via the top slider. Resizes the buffer cleanly
    without losing already-captured recent frames.
  - In-memory clip list ("Clip 1 - 19:45:12 (2:00)") with built-in GDI+ viewer:
    Play/Pause, timeline scrubber, Replay, and Delete (to free RAM).
  - Live Buffer / Clips / Total RAM usage readout.
  - Short Windows confirmation beep (MessageBeep) when a clip is captured.
  - Closing the window with X hides it to the background so recording continues.
    Click "Quit App" to exit cleanly.


CONFIGURATION (top of main.cpp)
-------------------------------
  DEFAULT_CLIP_SECONDS = 120    // Initial buffer length (30-300)
  CAPTURE_FPS          = 12     // Frames per second (10-15 recommended)
  MAX_WIDTH            = 960    // Max frame width in px (0 = native)
  JPEG_QUALITY         = 65     // 1-100 JPEG quality in RAM
  PLAY_SOUND           = true   // MessageBeep on capture
  SHOW_TOAST           = true   // Corner "Clipped!" popup on capture
  TOAST_DURATION_MS    = 2500   // How long the corner popup stays visible
  START_MENU_HIDDEN    = false  // true = start hidden until menu hotkey


FILES INCLUDED
--------------
  main.cpp                                Win32 + GDI/GDI+ GUI, toast, hotkeys
  clipper_core.hpp                        Platform-independent C++17 core
  test_core.cpp                           Unit test for clipper_core.hpp
  CMakeLists.txt                          CMake build configuration
  build_windows.bat                       One-click MSVC / MinGW-w64 builder
  .github/workflows/build-windows.yml     GitHub Actions Windows .exe builder
  README.txt                              This file
