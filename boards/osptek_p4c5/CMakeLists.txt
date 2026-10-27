# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_register(
    SRCS "p4c5_board.c" "p4c5_lcd.c" "p4c5_pad.c" "p4c5_panel.c" "p4c5_touch.c"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES pcsx_platform p4_shared
    PRIV_REQUIRES
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_ppa
        esp_hw_support
        esp_lcd
        esp_mm
        esp_psram
        esp_rom
        esp_timer
        heap
        log
)
