cmake_minimum_required(VERSION 3.16)
project(screen_clipper LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(WIN32)
    add_executable(screen_clipper WIN32 main.cpp clipper_core.hpp)
    target_link_libraries(screen_clipper PRIVATE
        gdi32
        gdiplus
        user32
        comctl32
        ole32
        winmm
    )
    if(MSVC)
        target_compile_options(screen_clipper PRIVATE /O2 /W4 /EHsc /utf-8)
    else()
        target_compile_options(screen_clipper PRIVATE -O2 -Wall -Wextra)
        target_link_options(screen_clipper PRIVATE -mwindows -static-libgcc -static-libstdc++)
    endif()
else()
    message(STATUS "Non-Windows platform detected: building core unit tests only.")
    add_executable(test_core test_core.cpp clipper_core.hpp)
endif()
