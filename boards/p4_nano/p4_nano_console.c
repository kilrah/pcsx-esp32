/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_nano_console.h"
#include "p4_nano_lcd.h"
#include "pcsx_control.h"
#include "pcsx_profile.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

/* Each write also takes about 32 bytes; writers wait for space. */
#define CONSOLE_TX_BYTES 4096
#define LINE_BYTES 512

static const char *TAG = "p4_nano";
static SemaphoreHandle_t lock;

/* Console commands, one per line. */
static void console_task(void *arg)
{
    char line[32];
    size_t length = 0;

    for (;;)
    {
        char c;
        if (uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, &c, 1, portMAX_DELAY) != 1)
            continue;
        if (c != '\r' && c != '\n')
        {
            if (length < sizeof(line) - 1)
                line[length++] = c;
            continue;
        }
        line[length] = '\0';
        length = 0;
        if (line[0])
            pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
        if (strcmp(line, "screenshot") == 0)
        {
            esp_err_t result = p4_nano_lcd_screenshot();
            if (result != ESP_OK)
                ESP_LOGW(TAG, "Screenshot failed: %s", esp_err_to_name(result));
        }
        else if (strcmp(line, "stop") == 0)
            pcsx_control_set_running(false);
        else if (strcmp(line, "resume") == 0)
            pcsx_control_set_running(true);
        else if (strcmp(line, "status") == 0)
            pcsx_control_status();
    }
}

/* With UART as the only console, writes each message with one driver call;
   the VFS path makes one call per character. Longer messages and other
   console setups go through the VFS. */
static int console_write(const char *format, va_list args)
{
    int length;

    if (!lock)
        return vprintf(format, args);
    xSemaphoreTake(lock, portMAX_DELAY);
#if CONFIG_ESP_CONSOLE_SECONDARY_NONE
    static char text[LINE_BYTES], line[2 * LINE_BYTES];
    va_list copy;

    va_copy(copy, args);
    length = vsnprintf(text, sizeof(text), format, args);
    if (length >= 0 && (size_t)length < sizeof(text))
    {
        size_t size = 0;
        for (int i = 0; i < length; i++)
        {
            if (text[i] == '\n')
                line[size++] = '\r';
            line[size++] = text[i];
        }
        uart_write_bytes(CONFIG_ESP_CONSOLE_UART_NUM, line, size);
    }
    else
        length = vprintf(format, copy);
    va_end(copy);
#else
    length = vprintf(format, args);
#endif
    xSemaphoreGive(lock);
    return length;
}

/* Output inside a profiling range marks it. */
static int console_vprintf(const char *format, va_list args)
{
    pcsx_profile_output_begin(false);
    int length = console_write(format, args);
    pcsx_profile_output_end(false);
    return length;
}

int p4_nano_console_printf(const char *format, ...)
{
    va_list args;
    int length;

    pcsx_profile_output_begin(true);
    va_start(args, format);
    length = console_write(format, args);
    va_end(args);
    pcsx_profile_output_end(true);
    return length;
}

void p4_nano_console_drain(void)
{
    fflush(stdout);
    if (uart_is_driver_installed(CONFIG_ESP_CONSOLE_UART_NUM))
        uart_wait_tx_done(CONFIG_ESP_CONSOLE_UART_NUM, portMAX_DELAY);
}

void p4_nano_console_start(void)
{
    if (uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, 256, CONSOLE_TX_BYTES, 0, NULL, 0)
            != ESP_OK)
    {
        ESP_LOGW(TAG, "Console commands unavailable");
        return;
    }
    uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
    lock = xSemaphoreCreateMutex();
    if (lock)
        esp_log_set_vprintf(console_vprintf);
    if (xTaskCreatePinnedToCore(console_task, "pcsx_console", 3072, NULL,
            tskIDLE_PRIORITY + 1, NULL, tskNO_AFFINITY) != pdPASS)
        ESP_LOGW(TAG, "Console commands unavailable");
}
