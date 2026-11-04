/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "esp_log.h"
#include "esp_private/startup_internal.h"
#include "sdkconfig.h"

/* GPIO 24 and 25 are the USB Serial/JTAG pins and GPIO 26 a USB OTG pin.
   Driving them drops the only USB link. */
#if !CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#error "WT9234-TINY needs the USB Serial/JTAG console (sdkconfig.wt9234.defaults)"
#endif
_Static_assert(CONFIG_PCSX_LCD_PIN_DC == 23 && CONFIG_PCSX_LCD_PIN_RESET == -1,
               "WT9234-TINY LCD pins are D/C 23 and no reset");
_Static_assert(CONFIG_PCSX_LCD_PIN_DC < 24 || CONFIG_PCSX_LCD_PIN_DC > 26,
               "LCD D/C on a USB pin");
_Static_assert(CONFIG_PCSX_LCD_PIN_RESET < 24 || CONFIG_PCSX_LCD_PIN_RESET > 26,
               "LCD reset on a USB pin");
#if CONFIG_PCSX_P4_WIFI
#error "WT9234-TINY has no known Wi-Fi co-processor"
#endif
#if CONFIG_PCSX_P4_AUDIO && !CONFIG_PCSX_P4_AUDIO_CODEC_OPTIONAL
#error "WT9234-TINY has no codec on I2C 7/8"
#endif

static const char *TAG = "wt9234";

/* Linked by name (CMakeLists.txt) to keep this object and its init. */
void wt9234_board_keep(void)
{
}

ESP_SYSTEM_INIT_FN(wt9234_board_name, SECONDARY, BIT(0), 100)
{
    ESP_EARLY_LOGI(TAG, "Board: WT9234-TINY");
    return ESP_OK;
}
