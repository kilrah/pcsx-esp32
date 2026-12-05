# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_register(
    SRCS "jc1060_board.c" "jc1060_panel.c" "jc1060_touch.c"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES pcsx_platform p4_shared p4_dsi
    PRIV_REQUIRES
        esp_driver_gpio
        esp_driver_i2c
        esp_lcd
        log
)
