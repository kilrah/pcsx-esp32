# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_register(
    SRCS "pcsx_control.c" "pcsx_profile.c" "pcsx_profile_pc.c" "pcsx_serial.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES esp_psram heap log esp_timer esp_driver_gptimer
)
