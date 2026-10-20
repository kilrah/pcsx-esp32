# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

# Code shared by the ESP32-P4 boards: menu, OSD, UI drawing, settings,
# screenshots. The board provides the functions in p4_board.h.
idf_component_register(
    SRCS "p4_crc.c" "p4_deflate.c" "p4_font.c" "p4_menu.c" "p4_osd.c" "p4_screen.c"
        "p4_settings.c" "p4_ui.c"
    INCLUDE_DIRS "include"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES esp_common pcsx_platform
    PRIV_REQUIRES $ENV{PCSX_BOARD} esp_driver_tsens esp_psram esp_rom esp_timer heap log
)
