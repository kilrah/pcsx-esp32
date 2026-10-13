# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_register(
    SRCS "espemu_board.c" "espemu_host.c"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES pcsx_platform
    PRIV_REQUIRES esp_psram heap log esp_eth esp_event esp_netif lwip vfs esp_timer
)
