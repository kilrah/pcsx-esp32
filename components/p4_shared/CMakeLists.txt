# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

# Code shared by the ESP32-P4 boards: menu, OSD, UI drawing, settings,
# screenshots, console, files, sound, SD card, game choice, cache, frame
# conversion, Wi-Fi screens and File Transfer. The board provides the
# functions in p4_board.h.
set(pad_srcs)
if(CONFIG_PCSX_P4_VIRTUAL_PAD)
    set(pad_srcs "p4_i2c.c" "p4_virtual_pad.c")
endif()
idf_component_register(
    SRCS "p4_crc.c" "p4_deflate.c" "p4_font.c" "p4_keyboard.c" "p4_menu.c" "p4_osd.c"
        "p4_screen.c" "p4_settings.c" "p4_transfer.c" "p4_transfer_ui.c" "p4_ui.c"
        "p4_wifi_ui.c"
        "p4_board.c" "p4_console.c" "p4_file.c" "p4_fill.c" "p4_frames.c" "p4_lcd_workers.c" "p4_ppa.c"
        "p4_audio.c" "p4_audio_dot.c" "p4_audio_dot_esp_pie.S"
        "p4_audio_play.c" "p4_boot.c" "p4_cache.c" "p4_convert.c"
        "p4_panic.c" "p4_restart.c" "p4_sdmount.c" "p4_sdread.c" ${pad_srcs}
    INCLUDE_DIRS "include"
    EMBED_TXTFILES "transfer.html"
    LDFRAGMENTS "p4_boot.lf"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES esp_common pcsx_platform
    PRIV_REQUIRES $ENV{PCSX_BOARD}
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_i2s
        esp_driver_ppa
        esp_driver_sdmmc
        esp_driver_tsens
        esp_driver_uart
        esp_driver_usb_serial_jtag
        esp_hal_wdt
        esp_http_server
        esp_hw_support
        esp_app_format
        esp_partition
        esp_driver_bitscrambler
        esp_driver_dma
        esp_mm
        esp_psram
        esp_rom
        esp_timer
        fatfs
        heap
        log
        p4_usb_pad
        p4_wifi
        sdmmc
)

# Use the RTC watchdog for normal and panic restarts.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_restart_noos")
# CPU1 waits for the scheduler in its start-up delay (p4_boot.c).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_rom_delay_us")
if(CONFIG_PCSX_P4_PANIC_RECORDS)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
endif()

if(CONFIG_PCSX_GPU_THREAD_VOUT)
    target_bitscrambler_add_src("bgr555_rgb565.bsasm")
endif()
