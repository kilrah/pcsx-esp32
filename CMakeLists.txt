# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.16)

set(IDF_TARGET "esp32p4" CACHE STRING "ESP-IDF target")
set(PCSX_BOARD "espemu" CACHE STRING "Board backend: espemu or p4_nano")
set_property(CACHE PCSX_BOARD PROPERTY STRINGS espemu p4_nano)
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/boards/${PCSX_BOARD}/CMakeLists.txt")
    message(FATAL_ERROR "Unknown PCSX_BOARD: ${PCSX_BOARD}")
endif()

# Component requirement scripts see the board through the environment.
set(ENV{PCSX_BOARD} "${PCSX_BOARD}")
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/boards/${PCSX_BOARD}")

if(NOT PCSX_BOARD STREQUAL "espemu")
    # Keep the board configuration apart from the ESP-EMU one.
    if(NOT DEFINED SDKCONFIG)
        set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
    endif()
    if(NOT DEFINED SDKCONFIG_DEFAULTS)
        set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.${PCSX_BOARD}.defaults")
    endif()
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(pcsx_esp32)
