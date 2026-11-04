# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

# WT9234-TINY: the P4 Nano board code with the WT9234 pins and console.
idf_component_register(
    SRCS "../p4_nano/p4_nano_board.c" "../p4_nano/p4_nano_lcd.c" "wt9234_board.c"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES pcsx_platform p4_shared
    PRIV_REQUIRES
        esp_driver_gpio
        esp_driver_ppa
        esp_driver_sdmmc
        esp_driver_spi
        esp_app_format
        esp_lcd
        esp_mm
        esp_partition
        esp_psram
        esp_rom
        esp_timer
        fatfs
        heap
        log
        sdmmc
)

# Nothing else refers to wt9234_board.c; its init function is static.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u wt9234_board_keep")
