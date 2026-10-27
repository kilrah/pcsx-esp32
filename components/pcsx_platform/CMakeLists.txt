# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_register(
    SRCS "pcsx_control.c" "pcsx_memcard.c" "pcsx_memcard_file.c" "pcsx_profile.c"
        "pcsx_profile_calls.c" "pcsx_profile_pc.c" "pcsx_png.c" "pcsx_preview.c" "pcsx_serial.c"
        "pcsx_sleep.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES esp_psram heap log esp_timer esp_driver_gptimer esp_rom
)

# Counts calls by call site; the names match WRAPPED in pcsx_profile_calls.c.
if(CONFIG_PCSX_PROFILE_CALLS)
    foreach(name memset memcpy esp_cache_msync slock_lock slock_unlock scond_signal scond_wait
            pthread_mutex_lock pthread_mutex_unlock pthread_mutex_trylock xQueueSemaphoreTake
            xQueueGenericSend __udivdi3 vTaskDelay)
        target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${name}")
    endforeach()
endif()
