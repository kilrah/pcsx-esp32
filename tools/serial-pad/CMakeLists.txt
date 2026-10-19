# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.16)

project(pcsx_serial_pad LANGUAGES C)

find_package(SDL2 2.0.18 CONFIG QUIET)

if(TARGET SDL2::SDL2)
    set(SERIAL_PAD_SDL2 SDL2::SDL2)
elseif(TARGET SDL2::SDL2-static)
    set(SERIAL_PAD_SDL2 SDL2::SDL2-static)
elseif(NOT WIN32)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2>=2.0.18)
    set(SERIAL_PAD_SDL2 PkgConfig::SDL2)
else()
    message(FATAL_ERROR "SDL2 was not found. Pass CMAKE_PREFIX_PATH or use a vcpkg toolchain.")
endif()

add_executable(serial-pad
    src/main.c
    src/keys.c
    src/pad.c
    src/serial.c
)

target_compile_features(serial-pad PRIVATE c_std_11)
target_include_directories(serial-pad PRIVATE
    src
    "${CMAKE_CURRENT_LIST_DIR}/../../components/pcsx_platform/include"
)
target_link_libraries(serial-pad PRIVATE ${SERIAL_PAD_SDL2})

if(MSVC)
    target_compile_options(serial-pad PRIVATE /W4)
    target_compile_definitions(serial-pad PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(serial-pad PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
