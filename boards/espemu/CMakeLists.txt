# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

idf_component_register(
    SRCS "espemu_board.c"
    INCLUDE_DIRS "include"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES esp_common
    PRIV_REQUIRES esp_psram heap log
)
