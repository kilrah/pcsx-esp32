# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_get_property(pcsx_component_dir pcsx COMPONENT_DIR)

idf_component_register(
    SRCS "app_main.c" "cpu0_stack.S" "pcsx_core_time.c" "pcsx_frameskip.c" "pcsx_frontend.c" "pcsx_gpu_limit.c"
        "pcsx_map.c" "pcsx_pacing.c" "pcsx_state.c" "pcsx_threads.c" "pcsx_vout.c"
    PRIV_INCLUDE_DIRS "${pcsx_component_dir}/core/frontend" "${pcsx_component_dir}/rv32rec"
    PRIV_REQUIRES $ENV{PCSX_BOARD} pcsx_platform pcsx log heap esp_hw_support esp_timer
        pthread esp_rom
)

# MDEC decoding placement and the P4 vector output; see
# components/pcsx/CMakeLists.txt.
target_include_directories(${COMPONENT_LIB} PRIVATE "${pcsx_component_dir}/mdec")
# unai_fill: board fills for the renderer
target_include_directories(${COMPONENT_LIB} PRIVATE "${pcsx_component_dir}/unai")
# gpu.h: video RAM for the range checks
target_include_directories(${COMPONENT_LIB} PRIVATE "${pcsx_component_dir}/core/plugins/gpulib")
if(CONFIG_IDF_TARGET_ESP32P4 AND NOT "$ENV{PCSX_BOARD}" STREQUAL "espemu")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PCSX_MDEC_RGB24 PCSX_SPU_MIX)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${pcsx_component_dir}/spu")
endif()

if(CONFIG_PCSX_GPU_THREAD)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE USE_ASYNC_GPU)
    set(flip_header "${pcsx_component_dir}/core/frontend/plugin_lib.h")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${flip_header}")
    file(STRINGS "${flip_header}" pending_flip REGEX "^struct pl_vout_async ")
    if(pending_flip)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE PCSX_PENDING_FLIP)
    endif()
    # Times flip requests for Auto frameskip; see pcsx_frontend.c.
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=gpu_async_flip")
endif()

# Counts frames frameskip skipped; see pcsx_frontend.c.
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=GPUwriteStatus")

# Times core units that are called directly; see pcsx_core_time.c.
if(CONFIG_PCSX_PROFILE_SPLIT)
    foreach(name gteDispatch psxDma0 psxDma1 mdec0Interrupt mdec1Interrupt
            cdra_readTrack cdra_readCDDA cdra_readSub xa_decode_sector
            psxHwRead8 psxHwRead16 psxHwRead32 psxHwWrite8 psxHwWrite16 psxHwWrite32
            psxRcntUpdate)
        target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${name}")
    endforeach()
endif()
