# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

# Wi-Fi for the menu through an ESP-Hosted co-processor.
if("$ENV{IDF_COMPONENT_MANAGER}" STREQUAL "0")
    set(p4_wifi_hosted espressif__esp_hosted)
    set(p4_wifi_remote espressif__esp_wifi_remote)
else()
    set(p4_wifi_hosted esp_hosted)
    set(p4_wifi_remote esp_wifi_remote)
endif()

idf_component_register(
    SRCS "p4_wifi.c"
    INCLUDE_DIRS "include"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES esp_common
    PRIV_REQUIRES esp_event esp_mm esp_netif esp_wifi heap log mbedtls
        ${p4_wifi_hosted} ${p4_wifi_remote}
    LDFRAGMENTS "p4_wifi.lf"
)

# Keeps ESP-Hosted from starting at boot (p4_wifi.c).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_hosted_init")
