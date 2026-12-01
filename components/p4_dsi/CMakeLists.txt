# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

# Output to a MIPI DSI panel with the PPA, status bars, the touch virtual
# pad and the menu layers; the board describes the panel and the touch chip.
idf_component_register(
    SRCS "p4_dsi_board.c" "p4_dsi_lcd.c" "p4_dsi_pad.c" "p4_dsi_touch.c"
    INCLUDE_DIRS "include"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES pcsx_platform p4_shared esp_lcd esp_driver_i2c
    PRIV_REQUIRES
        esp_driver_gpio
        esp_driver_ppa
        esp_hw_support
        esp_mm
        esp_psram
        esp_rom
        esp_timer
        heap
        log
)
