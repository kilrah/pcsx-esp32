# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.16)

set(IDF_TARGET "esp32p4" CACHE STRING "ESP-IDF target")
set(PCSX_BOARD "espemu" CACHE STRING "Board backend: espemu, p4_nano, wt9234 or osptek_p4c5")
set_property(CACHE PCSX_BOARD PROPERTY STRINGS espemu p4_nano wt9234 osptek_p4c5)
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
    if(NOT DEFINED SDKCONFIG_DEFAULTS AND PCSX_BOARD STREQUAL "wt9234")
        # The P4 Nano defaults, then the WT9234-TINY console.
        set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.p4_nano.defaults;sdkconfig.wt9234.defaults")
    elseif(NOT DEFINED SDKCONFIG_DEFAULTS)
        set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.${PCSX_BOARD}.defaults")
    endif()
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(pcsx_esp32)
