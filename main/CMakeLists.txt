# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_get_property(pcsx_component_dir pcsx COMPONENT_DIR)

idf_component_register(
    SRCS "app_main.c" "pcsx_core_time.c" "pcsx_frontend.c" "pcsx_threads.c" "pcsx_vout.c"
    PRIV_INCLUDE_DIRS "${pcsx_component_dir}/core/frontend" "${pcsx_component_dir}/rv32rec"
    PRIV_REQUIRES $ENV{PCSX_BOARD} pcsx_platform pcsx log heap esp_hw_support esp_timer
        pthread
)

if(CONFIG_PCSX_GPU_THREAD)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${pcsx_component_dir}/core/plugins/gpulib")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE USE_ASYNC_GPU)
endif()

# Times core units that are called directly; see pcsx_core_time.c.
if(CONFIG_PCSX_PROFILE_SPLIT)
    foreach(name gteDispatch psxDma0 psxDma1 mdec0Interrupt mdec1Interrupt
            cdra_readTrack cdra_readCDDA cdra_readSub xa_decode_sector
            psxHwRead8 psxHwRead16 psxHwRead32 psxHwWrite8 psxHwWrite16 psxHwWrite32
            psxRcntUpdate)
        target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${name}")
    endforeach()
endif()
