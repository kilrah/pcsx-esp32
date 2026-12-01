# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_register(
    SRCS "p4c5_board.c" "p4c5_panel.c" "p4c5_touch.c"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES pcsx_platform p4_shared p4_dsi
    PRIV_REQUIRES
        esp_driver_gpio
        esp_driver_i2c
        esp_lcd
        log
)
