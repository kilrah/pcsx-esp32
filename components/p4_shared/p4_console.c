/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_menu.h"
#include "p4_audio.h"
#include "p4_board.h"
#include "p4_console.h"
#include "p4_file.h"
#include "pcsx_control.h"
#include "pcsx_profile.h"
#include "pcsx_serial.h"
#include "pcsx_sleep.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/uart.h"
#include "driver/uart_vfs.h"
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#if CONFIG_PCSX_P4_USB_PAD
#include "p4_usb_pad.h"
#endif
#if CONFIG_PCSX_P4_VIRTUAL_PAD
#include "esp_timer.h"
#include "p4_virtual_pad.h"
#endif

/* Reserve space for TX ring-buffer bookkeeping. */
#define CONSOLE_TX_BYTES 4096
#define TX_MARGIN 32
/* Other tasks run this long after each base64 line (VFS consoles). */
#define BASE64_YIELD_US 500
#define LINE_BYTES 512
/* Wait for the game to stop before a game change */
#define GAME_HOLD_MS 2000
#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* Touch polls: while the menu or the pad shows, and while the pad is hidden */
#define TOUCH_POLL_MS 20
#define TOUCH_IDLE_MS 250
#endif

static const char *TAG = "p4_nano";
static SemaphoreHandle_t lock;
#if CONFIG_PCSX_GPU_APPROX
static const char *const approx_keys[PCSX_GPU_APPROX_MODES] = {"off", "auto", "auto+", "full",
    "flat", "auto+flat", "full+flat"};
#endif
#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* With touch: the buttons of the last message and its time, apart from the
   held set the game sees, which the menu clears. */
static uint16_t serial_held;
static int64_t serial_us;
#endif

/* File, game and state commands use the SD card. */
static bool card_ready(void)
{
    if (p4_sd_ready())
        return true;
    ESP_LOGW(TAG, "SD card unavailable");
    return false;
}

static bool state_command(const char *line)
{
    bool load = strncmp(line, "load", 4) == 0;
    if (!load && strncmp(line, "save", 4) != 0)
        return false;
    unsigned slot = 0;
    if (!strcmp(line + 4, " auto"))
        slot = PCSX_CONTROL_AUTO_SLOT;
    else if (line[4])
    {
        if (line[4] != ' ' || line[5] < '0' || line[5] > '9' || line[6])
        {
            ESP_LOGW(TAG, "Use save [0-9|auto] or load [0-9|auto]");
            return true;
        }
        slot = line[5] - '0';
    }
    if (!card_ready())
        return true;
    if (!pcsx_control_request_state(load, slot, false))
        ESP_LOGW(TAG, "State request busy");
    return true;
}

/* Reads a decimal number that ends at stop. */
static bool parse_count(const char **text, char stop, uint32_t *value)
{
    char *end;
    unsigned long n;

    if (**text < '0' || **text > '9')
        return false;
    n = strtoul(*text, &end, 10);
    if (*end != stop || n > UINT32_MAX)
        return false;
    *value = n;
    *text = end + 1;
    return true;
}

/* measure WARMUP FRAMES: one frame range counted from the next frame. */
static void measure_command(const char *args)
{
    uint32_t warmup, frames;

    if (!parse_count(&args, ' ', &warmup) || !parse_count(&args, '\0', &frames))
        ESP_LOGW(TAG, "Use measure WARMUP FRAMES");
    else if (!pcsx_profile_measure(warmup, frames))
        ESP_LOGW(TAG, "Measure busy or invalid");
    else
    {
        if (pcsx_board_frame_rate(NULL, NULL) != PCSX_FRAME_RATE_GAME)
            ESP_LOGI(TAG, "Frame Rate is Game for the range");
        if (!pcsx_board_stalls())
            ESP_LOGI(TAG, "CPU stalls are off");
#if CONFIG_PCSX_GPU_APPROX
        if (pcsx_control_gpu_approx() != PCSX_GPU_APPROX_OFF)
            ESP_LOGI(TAG, "GPU approx is %s", approx_keys[pcsx_control_gpu_approx()]);
#endif
        /* A game stopped after a load starts the count with its next frame. */
        p4_menu_close();
        pcsx_control_set_running(true);
    }
}

static void resume(void)
{
    p4_menu_close();
    pcsx_control_set_running(true);
}

static void framerate_command(const char *args)
{
    if (!strncmp(args, "threshold", 9) && (!args[9] || args[9] == ' '))
    {
        unsigned threshold;
        if (args[9])
        {
            args += 10;
            uint32_t value;
            if (!parse_count(&args, '\0', &value) || !p4_menu_set_frame_rate_threshold(value))
            {
                ESP_LOGW(TAG, "Use framerate threshold [10-90 in steps of 10]");
                return;
            }
        }
        pcsx_board_frame_rate(&threshold, NULL);
        ESP_LOGI(TAG, "Auto Threshold: %u%%", threshold);
        return;
    }

    if (*args && !p4_menu_set_frame_rate(args))
    {
        ESP_LOGW(TAG, "Use framerate [game|auto|60|45|30|24|20]");
        return;
    }
    ESP_LOGI(TAG, "Frame Rate: %s", p4_menu_frame_rate_name(pcsx_board_frame_rate(NULL, NULL)));
}

static void status(void)
{
    int db;

    pcsx_control_status();
    p4_menu_status();
    if (p4_audio_volume(0, &db))
        ESP_LOGI(TAG, "Volume: %d dB", db);
    else
        ESP_LOGI(TAG, "Volume: no speaker");
}

/* Prints the volume after steps of 3 dB; false without a speaker. */
static bool volume(int steps)
{
    int db;

    if (!p4_audio_volume(steps, &db))
    {
        ESP_LOGW(TAG, "Volume: no speaker");
        return false;
    }
    ESP_LOGI(TAG, "Volume: %d dB", db);
    return true;
}

/* "mute": the state; "mute on|off" mutes or unmutes the DAC. */
static void mute_command(int on)
{
    bool state;

    if (!p4_audio_mute(on, &state))
        ESP_LOGW(TAG, "Mute: no speaker");
    else
        ESP_LOGI(TAG, "Mute: %s", state ? "on" : "off");
}

/* "audio": the state; "audio on|off"; "audio stretch wsola|rate|off" */
static void audio_command(const char *args)
{
    int mode = !strncmp(args, "stretch ", 8) ? p4_audio_stretch(args + 8) : -1;
    int on = !strcmp(args, "on") ? 1 : !strcmp(args, "off") ? 0 : -1;
    const char *name;
    bool enabled;

    if (args[0] && on < 0 && mode < 0)
    {
        ESP_LOGW(TAG, "Use audio [on|off|stretch wsola|rate|off]");
        return;
    }
    if (args[0] ? !p4_audio_set(on, mode) : !p4_audio_state(&enabled, &name))
    {
        ESP_LOGW(TAG, "Audio: no speaker");
        return;
    }
    p4_audio_state(&enabled, &name);
    ESP_LOGI(TAG, "Audio: %s, stretch %s", enabled ? "on" : "off", name);
}

#if CONFIG_PCSX_GPU_APPROX
/* "approx": the state; "approx off|auto|auto+|full": half horizontal
   texture resolution nowhere, on magnified textures or everywhere;
   "flat", "auto+flat", "full+flat": also Gouraud polygons with near vertex
   colors drawn flat (saved with the menu settings) */
static void approx_command(const char *args)
{
    int mode = -1;

    for (int i = 0; i < PCSX_GPU_APPROX_MODES; i++)
        if (!strcmp(args, approx_keys[i]))
            mode = i;
    if (args[0] && mode < 0)
    {
        ESP_LOGW(TAG, "Use approx [off|auto|auto+|full|flat|auto+flat|full+flat]");
        return;
    }
    if (mode >= 0)
        pcsx_control_set_gpu_approx((enum pcsx_gpu_approx)mode);
    ESP_LOGI(TAG, "GPU approx: %s", approx_keys[pcsx_control_gpu_approx()]);
}

/* "flatdiff": Flat Max Diff; "flatdiff N": a Gouraud polygon whose vertex
   colors differ by at most N (0..255) in every channel is drawn flat in
   the Flat modes (saved with the menu settings) */
static void flatdiff_command(const char *args)
{
    if (args[0])
    {
        char *end;
        long diff = strtol(args, &end, 10);
        if (end == args || *end || diff < 0 || diff > 255)
        {
            ESP_LOGW(TAG, "Use flatdiff [0-255]");
            return;
        }
        pcsx_control_set_gpu_approx_flat((int)diff);
    }
    ESP_LOGI(TAG, "Flat max diff: %d%s", pcsx_control_gpu_approx_flat(),
            pcsx_control_gpu_approx() >= PCSX_GPU_APPROX_FLAT ? "" : " (Flat modes only)");
}
#endif

#if CONFIG_PCSX_PACE_GPU_TUNE
/* "pace [margin_us [cap_us]]": the frame-boundary hold while it is tuned
   (0 keeps a value) */
static void pace_command(const char *args)
{
    unsigned margin = 0, cap = 0;

    if (args[0] && sscanf(args, "%u %u", &margin, &cap) < 1)
    {
        ESP_LOGW(TAG, "Use pace [margin_us [cap_us]]");
        return;
    }
    pcsx_control_set_pace(margin, cap);
    uint32_t m, c;
    pcsx_control_pace(&m, &c);
    ESP_LOGI(TAG, "Pace: margin %"PRIu32" us, cap %"PRIu32" us", m, c);
}
#endif

/* Print or set the requested rule states. */
static void rule_command(const char *args)
{
    static const char *const names[PCSX_RULES] = {"prefetch"};
    static const char *const pins[3] = {"auto", "off", "on"};

    if (args[0])
    {
        unsigned rule;
        const char *pin = NULL;

        for (rule = 0; rule < PCSX_RULES; rule++)
        {
            size_t n = strlen(names[rule]);
            if (!strncmp(args, names[rule], n) && args[n] == ' ')
            {
                pin = args + n + 1;
                break;
            }
        }
        int value = !pin ? -2 : !strcmp(pin, "auto") ? -1 : !strcmp(pin, "off") ? 0 :
                !strcmp(pin, "on") ? 1 : -2;
        if (value < -1)
        {
            ESP_LOGW(TAG, "Use rule [prefetch on|off|auto]");
            return;
        }
        pcsx_control_pin_rule((enum pcsx_control_rule)rule, value);
    }
    ESP_LOGI(TAG, "Rules: prefetch %s", pins[pcsx_control_rule_pin(PCSX_RULE_PREFETCH) + 1]);
}

static void command_line(const char *line)
{
    if (line[0])
        pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
    if (strcmp(line, "screenshot") == 0 || strcmp(line, "screenshot raw") == 0)
    {
        esp_err_t result = p4_lcd_screenshot(!line[10]);
        if (result != ESP_OK)
            ESP_LOGW(TAG, "Screenshot failed: %s", esp_err_to_name(result));
    }
    else if (strcmp(line, "screencrc") == 0)
    {
        esp_err_t result = p4_lcd_screen_crc();
        if (result != ESP_OK)
            ESP_LOGW(TAG, "Screen CRC failed: %s", esp_err_to_name(result));
    }
    else if (strcmp(line, "stop") == 0)
        pcsx_control_set_running(false);
    else if (strcmp(line, "resume") == 0)
        resume();
    else if (strcmp(line, "status") == 0)
        status();
    else if (strncmp(line, "rule", 4) == 0 && (!line[4] || line[4] == ' '))
        rule_command(line[4] ? line + 5 : "");
    else if (strncmp(line, "measure", 7) == 0 && (!line[7] || line[7] == ' '))
        measure_command(line[7] ? line + 8 : line + 7);
    else if (strncmp(line, "framerate", 9) == 0 && (!line[9] || line[9] == ' '))
        framerate_command(line[9] ? line + 10 : line + 9);
    else if (strcmp(line, "info") == 0)
        p4_info();
    else if (strncmp(line, "file", 4) == 0 && (!line[4] || line[4] == ' '))
    {
        if (card_ready())
            p4_file_command(line[4] ? line + 5 : "");
    }
    else if (strcmp(line, "sd") == 0 || strncmp(line, "sd ", 3) == 0)
        p4_sd_command(line[2] ? line + 3 : "");
    else if (strncmp(line, "audio", 5) == 0 && (!line[5] || line[5] == ' '))
        audio_command(line[5] ? line + 6 : "");
#if CONFIG_PCSX_GPU_APPROX
    else if (strncmp(line, "approx", 6) == 0 && (!line[6] || line[6] == ' '))
        approx_command(line[6] ? line + 7 : "");
    else if (strncmp(line, "flatdiff", 8) == 0 && (!line[8] || line[8] == ' '))
        flatdiff_command(line[8] ? line + 9 : "");
#endif
#if CONFIG_PCSX_PACE_GPU_TUNE
    else if (strncmp(line, "pace", 4) == 0 && (!line[4] || line[4] == ' '))
        pace_command(line[4] ? line + 5 : "");
#endif
    else if (strcmp(line, "volume") == 0 || strcmp(line, "volume +") == 0
            || strcmp(line, "volume -") == 0)
        volume(!line[6] ? 0 : line[7] == '+' ? 1 : -1);
    else if (strcmp(line, "mute") == 0 || strcmp(line, "mute on") == 0
            || strcmp(line, "mute off") == 0)
        mute_command(!line[4] ? -1 : line[6] == 'n');
    else if (strcmp(line, "game") == 0 || strncmp(line, "game ", 5) == 0)
    {
        if (!card_ready())
            return;
        if (!line[4])
            p4_game(NULL);
        /* A menu screen may be changing files on the card. */
        else if (p4_menu_screen_active())
            ESP_LOGW(TAG, "Game change busy: a menu screen is open");
        /* The game stops while its card is stored before the restart. */
        else if (pcsx_control_hold(GAME_HOLD_MS))
        {
            p4_game(line + 5);
            pcsx_control_release();
        }
        else
            ESP_LOGW(TAG, "Game busy");
    }
    else
        state_command(line);
}

static const char *command_name(unsigned id)
{
    switch (id)
    {
    case PCSX_SERIAL_COMMAND_SAVE_STATE: return "save";
    case PCSX_SERIAL_COMMAND_LOAD_STATE: return "load";
    case PCSX_SERIAL_COMMAND_STATUS: return "status";
    case PCSX_SERIAL_COMMAND_HOME: return "home";
    case PCSX_SERIAL_COMMAND_SCREENSHOT: return "screenshot";
    case PCSX_SERIAL_COMMAND_STOP: return "stop";
    case PCSX_SERIAL_COMMAND_RESUME: return "resume";
    case PCSX_SERIAL_COMMAND_RESET: return "reset";
    case PCSX_SERIAL_COMMAND_VOLUME_DOWN: return "volume_down";
    case PCSX_SERIAL_COMMAND_VOLUME_UP: return "volume_up";
    default: return NULL;
    }
}

/* Runs one command and prints its SERIAL response line. Save, load and
   reset run later between frames and print their own result. */
static void serial_command(const struct pcsx_serial_input *input)
{
    unsigned id = PCSX_SERIAL_COMMAND_ID(input->command);
    unsigned arg = PCSX_SERIAL_COMMAND_ARG(input->command);
    const char *name = command_name(id), *result = "done";

    pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
    switch (id)
    {
    case PCSX_SERIAL_COMMAND_SAVE_STATE:
    case PCSX_SERIAL_COMMAND_LOAD_STATE:
        if (arg > PCSX_CONTROL_AUTO_SLOT)
            result = "invalid";
        else if (!p4_sd_ready()
                || !pcsx_control_request_state(id == PCSX_SERIAL_COMMAND_LOAD_STATE, arg, false))
            result = "busy";
        else
            result = "queued";
        break;
    case PCSX_SERIAL_COMMAND_STATUS:
        status();
        break;
    case PCSX_SERIAL_COMMAND_HOME:
        /* The menu saves and loads states on the card. */
        if (!p4_sd_ready() || !p4_menu_toggle(input->buttons))
            result = "busy";
        break;
    case PCSX_SERIAL_COMMAND_SCREENSHOT:
        if (p4_lcd_screenshot(true) != ESP_OK)
            result = "failed";
        break;
    case PCSX_SERIAL_COMMAND_STOP:
        pcsx_control_set_running(false);
        break;
    case PCSX_SERIAL_COMMAND_RESUME:
        resume();
        break;
    case PCSX_SERIAL_COMMAND_RESET:
        result = pcsx_control_request_reset() ? "queued" : "busy";
        break;
    case PCSX_SERIAL_COMMAND_VOLUME_DOWN:
    case PCSX_SERIAL_COMMAND_VOLUME_UP:
        if (!volume(id == PCSX_SERIAL_COMMAND_VOLUME_UP ? 1 : -1))
            result = "unsupported";
        break;
    default:
        result = "unsupported";
        break;
    }
    if (name)
        ESP_LOGI(TAG, "SERIAL seq=%"PRIu32" command=%s slot=%u result=%s", input->sequence,
                name, arg, result);
    else
        ESP_LOGI(TAG, "SERIAL seq=%"PRIu32" command=%u slot=%u result=%s", input->sequence,
                id, arg, result);
}

#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* Serial, touch and USB pad buttons for the menu, once per message or poll.
   Serial buttons expire alone; a touch or pad press between polls counts
   once. True if the menu took them. */
static bool touch_input(void)
{
    uint32_t pressed = p4_board_virtual_pressed();
    uint32_t held = p4_board_virtual_input();
#if CONFIG_PCSX_P4_USB_PAD
    pressed |= p4_usb_pad_pressed();
    held |= p4_usb_pad_read();
#endif
    uint16_t buttons = (uint16_t)(held | pressed);

    if (esp_timer_get_time() - serial_us <= PCSX_SERIAL_HOLD_US)
        buttons |= serial_held;
    /* The menu saves and loads states on the card. */
    if ((pressed & P4_VIRTUAL_PAD_MENU) && p4_sd_ready())
        p4_menu_toggle(buttons);
    return p4_menu_input(buttons);
}

#endif
/* While the menu is open, it takes the buttons and the game gets none. */
static void serial_input(void *context, const struct pcsx_serial_input *input)
{
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    if (p4_board_virtual_pad_available())
    {
        serial_held = input->buttons;
        serial_us = esp_timer_get_time();
        pcsx_serial_hold(touch_input() ? 0 : input->buttons);
    }
    else
#endif
    pcsx_serial_hold(p4_menu_input(input->buttons) ? 0 : input->buttons);
    if (input->command)
        serial_command(input);
}

static void serial_reject(void *context, enum pcsx_serial_reject reason)
{
    static const char *const reasons[] = {
        [PCSX_SERIAL_REJECT_VERSION] = "version",
        [PCSX_SERIAL_REJECT_TYPE] = "type",
        [PCSX_SERIAL_REJECT_SIZE] = "size",
    };
    ESP_LOGW(TAG, "SERIAL rejected reason=%s", reasons[reason]);
}

static void serial_line(void *context, const char *line)
{
    command_line(line);
}

static struct pcsx_serial_parser parser;
static const struct pcsx_serial_handler handler = {
    .line = serial_line,
    .input = serial_input,
    .reject = serial_reject,
};

static void console_receive(const uint8_t *data, size_t size)
{
    pcsx_serial_parse(&parser, data, size, &handler);
}

#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* The read timeout with touch. The reads do not end on touch, so touch is
   polled. */
static TickType_t touch_wait(void)
{
#if CONFIG_PCSX_P4_USB_PAD
    if (p4_usb_pad_active())
        return pdMS_TO_TICKS(TOUCH_POLL_MS);
#endif
    if (p4_menu_active() || p4_board_virtual_pad_enabled())
        return pdMS_TO_TICKS(TOUCH_POLL_MS);
    return pcsx_serial_release_expired() ? pdMS_TO_TICKS(50) : pdMS_TO_TICKS(TOUCH_IDLE_MS);
}

#endif
/* Text commands, one per line, and binary input messages. While buttons are
   held, wakes to release them after a silence; while the menu is open, wakes
   every 20 ms for its key repeat, scrolling and results. With touch, also
   polls the pad. */
static void console_task(void *arg)
{
#if !CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    const uart_port_t port = CONFIG_ESP_CONSOLE_UART_NUM;
#endif

    pcsx_serial_parser_init(&parser);
    for (;;)
    {
        uint8_t data[PCSX_SERIAL_MESSAGE_SIZE];
        size_t more = 0;
#if CONFIG_PCSX_P4_VIRTUAL_PAD
        bool touch = p4_board_virtual_pad_available();
#if CONFIG_PCSX_P4_USB_PAD
        touch |= p4_usb_pad_active();
#endif
        if (touch)
            touch_input();
#endif
        p4_menu_tick();
        TickType_t wait = p4_menu_active() ? pdMS_TO_TICKS(20)
                : pcsx_serial_release_expired() ? pdMS_TO_TICKS(50) : portMAX_DELAY;
#if CONFIG_PCSX_P4_VIRTUAL_PAD
        if (touch)
            wait = touch_wait();
#endif

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
        (void)more;
        if (usb_serial_jtag_read_bytes(data, 1, wait) != 1)
            continue;
        int count = usb_serial_jtag_read_bytes(data + 1, sizeof(data) - 1, 0);
        console_receive(data, 1 + (count > 0 ? count : 0));
#else
        if (uart_read_bytes(port, data, 1, wait) != 1)
            continue;
        if (uart_get_buffered_data_len(port, &more) == ESP_OK && more)
        {
            int count = uart_read_bytes(port, data + 1,
                    more < sizeof(data) - 1 ? more : sizeof(data) - 1, 0);
            console_receive(data, 1 + (count > 0 ? count : 0));
        }
        else
            console_receive(data, 1);
#endif
    }
}

#if CONFIG_ESP_CONSOLE_UART && CONFIG_ESP_CONSOLE_SECONDARY_NONE
/* Yield until the message fits to avoid spinning in the driver. */
static void write_uart(const char *data, size_t size)
{
    size_t room;

    while (uart_get_tx_buffer_free_size(CONFIG_ESP_CONSOLE_UART_NUM, &room) == ESP_OK
            && room < size + TX_MARGIN)
        vTaskDelay(1);
    uart_write_bytes(CONFIG_ESP_CONSOLE_UART_NUM, data, size);
}
#endif

/* With UART as the only console, writes each message with one driver call;
   the VFS path makes one call per character. Longer messages and other
   console setups go through the VFS. */
static int console_write(const char *format, va_list args)
{
    int length;

    if (!lock)
        return vprintf(format, args);
    xSemaphoreTake(lock, portMAX_DELAY);
#if CONFIG_ESP_CONSOLE_UART && CONFIG_ESP_CONSOLE_SECONDARY_NONE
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
        write_uart(line, size);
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

int p4_console_printf(const char *format, ...)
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

void p4_console_base64(const char *tag, const uint8_t *data, size_t size)
{
    static const char digits[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    /* 57 bytes make one 76-character line. */
    char line[80];

    for (size_t offset = 0; offset < size; offset += 57)
    {
        size_t count = size - offset < 57 ? size - offset : 57;
        int length = 0;

        for (size_t i = 0; i < count; i += 3)
        {
            const uint8_t *p = data + offset + i;
            uint32_t bits = p[0] << 16 | (i + 1 < count ? p[1] << 8 : 0) |
                    (i + 2 < count ? p[2] : 0);
            line[length++] = digits[bits >> 18 & 63];
            line[length++] = digits[bits >> 12 & 63];
            line[length++] = i + 1 < count ? digits[bits >> 6 & 63] : '=';
            line[length++] = i + 2 < count ? digits[bits & 63] : '=';
        }
        line[length] = '\0';
        p4_console_printf("%s %s\n", tag, line);
#if !(CONFIG_ESP_CONSOLE_UART && CONFIG_ESP_CONSOLE_SECONDARY_NONE)
        /* VFS can poll; direct UART writes yield while waiting for room. */
        pcsx_sleep_us(BASE64_YIELD_US);
#endif
    }
}

void p4_console_drain(void)
{
    fflush(stdout);
#if CONFIG_ESP_CONSOLE_UART
    if (uart_is_driver_installed(CONFIG_ESP_CONSOLE_UART_NUM))
        uart_wait_tx_done(CONFIG_ESP_CONSOLE_UART_NUM, portMAX_DELAY);
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    /* Bounded: without a host reading, the data does not leave. */
    if (usb_serial_jtag_is_driver_installed())
        usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(200));
#endif
}

void p4_console_start(void)
{
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    usb_serial_jtag_driver_config_t usj = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    usj.tx_buffer_size = CONSOLE_TX_BYTES;
    if (usb_serial_jtag_driver_install(&usj) != ESP_OK)
    {
        ESP_LOGW(TAG, "Console commands unavailable");
        return;
    }
    usb_serial_jtag_vfs_use_driver();
#else
    if (uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, 256, CONSOLE_TX_BYTES, 0, NULL, 0)
            != ESP_OK)
    {
        ESP_LOGW(TAG, "Console commands unavailable");
        return;
    }
    uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
#endif
    lock = xSemaphoreCreateMutex();
    if (lock)
        esp_log_set_vprintf(console_vprintf);
    /* File commands read the SD card in this task. */
    if (xTaskCreatePinnedToCore(console_task, "pcsx_console", 4096, NULL,
            tskIDLE_PRIORITY + 1, NULL, tskNO_AFFINITY) != pdPASS)
        ESP_LOGW(TAG, "Console commands unavailable");
}
