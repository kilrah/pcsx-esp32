# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_register(
    SRCS "p4_nano_board.c" "p4_nano_console.c" "p4_nano_file.c" "p4_nano_fill.c" "p4_nano_frames.c" "p4_nano_lcd.c" "p4_nano_ppa.c"
        "p4_nano_audio.c" "p4_nano_audio_dot.c" "p4_nano_audio_dot_esp_pie.S"
        "p4_nano_audio_play.c" "p4_nano_boot.c" "p4_nano_cache.c" "p4_nano_convert.c"
        "p4_nano_panic.c" "p4_nano_restart.c" "p4_nano_sdmount.c" "p4_nano_sdread.c"
    PRIV_INCLUDE_DIRS "include"
    LDFRAGMENTS "p4_nano_boot.lf"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES pcsx_platform p4_shared
    PRIV_REQUIRES
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_i2s
        esp_driver_ppa
        esp_driver_sdmmc
        esp_driver_spi
        esp_driver_tsens
        esp_driver_uart
        esp_driver_usb_serial_jtag
        esp_hal_wdt
        esp_app_format
        esp_driver_bitscrambler
        esp_driver_dma
        esp_rom
        esp_lcd
        esp_mm
        esp_partition
        esp_psram
        esp_timer
        fatfs
        heap
        log
        sdmmc
)

# Use the RTC watchdog for normal and panic restarts.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_restart_noos")
# CPU1 waits for the scheduler in its start-up delay (p4_nano_boot.c).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_rom_delay_us")
if(CONFIG_PCSX_P4_PANIC_RECORDS)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
endif()

if(CONFIG_PCSX_P4_CONVERT_DMA)
    target_bitscrambler_add_src("bgr555_rgb565.bsasm")
endif()
