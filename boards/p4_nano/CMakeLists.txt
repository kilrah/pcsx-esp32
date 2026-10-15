# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_register(
    SRCS "p4_nano_board.c" "p4_nano_console.c" "p4_nano_font.c" "p4_nano_frames.c" "p4_nano_lcd.c" "p4_nano_osd.c"
    PRIV_INCLUDE_DIRS "include"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES pcsx_platform
    PRIV_REQUIRES
        esp_driver_gpio
        esp_driver_ppa
        esp_driver_sdmmc
        esp_driver_spi
        esp_driver_tsens
        esp_driver_uart
        esp_rom
        esp_lcd
        esp_mm
        esp_psram
        esp_timer
        fatfs
        heap
        log
        sdmmc
)
