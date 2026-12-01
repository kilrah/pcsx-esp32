/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

static char uart[4096];
static size_t uart_size;
static unsigned uart_calls;
vprintf_like_t mock_vprintf;

int uart_write_bytes(int port, const void *data, size_t size)
{
    assert(uart_size + size <= sizeof(uart));
    memcpy(uart + uart_size, data, size);
    uart_size += size;
    uart_calls++;
    return size;
}

static size_t tx_room = 4096;
static unsigned tx_waits;

int uart_get_tx_buffer_free_size(int port, size_t *size)
{
    *size = tx_room;
    return 0;
}

void pcsx_sleep_us(uint32_t us)
{
    (void)us;
}

/* Model TX progress while the writer sleeps. */
void vTaskDelay(unsigned ticks)
{
    assert(ticks == 1);
    tx_waits++;
    tx_room += 200;
}

int mock_warnings;
static char logs[2048];
static size_t log_size;

void mock_log(char level, const char *format, ...)
{
    va_list args;

    va_start(args, format);
    if (level == 'W')
        mock_warnings++;
    logs[log_size++] = level;
    logs[log_size++] = ' ';
    log_size += vsnprintf(logs + log_size, sizeof(logs) - log_size, format, args);
    logs[log_size++] = '\n';
    logs[log_size] = '\0';
    assert(log_size < sizeof(logs) - 256);
    va_end(args);
}

static int64_t now_us;
int64_t esp_timer_get_time(void)
{
    return now_us;
}

#include "p4_console.c"

static int running = -1;
static unsigned statuses, measures, games;
static uint32_t measure_args[2];
static bool measure_busy;
static char game_arg[200];
void pcsx_control_set_running(bool value)
{
    running = value;
}
static int rule_pins[PCSX_RULES] = {-1};
void pcsx_control_pin_rule(enum pcsx_control_rule rule, int pin) { rule_pins[rule] = pin; }
int pcsx_control_rule_pin(enum pcsx_control_rule rule) { return rule_pins[rule]; }

void pcsx_control_status(void)
{
    statuses++;
}
bool pcsx_profile_measure(uint32_t warmup, uint32_t frames)
{
    if (measure_busy || !frames)
        return false;
    measures++;
    measure_args[0] = warmup;
    measure_args[1] = frames;
    return true;
}
static const int rates[] = {0, -1, 60, 45, 30, 24, 20};
static const char *const rate_keys[] = {"game", "auto", "60", "45", "30", "24", "20"};
static unsigned rate_index, auto_threshold = 50;

int pcsx_board_frame_rate(unsigned *threshold, uint32_t *changes)
{
    if (threshold)
        *threshold = auto_threshold;
    return rates[rate_index];
}

const char *p4_menu_frame_rate_name(int rate)
{
    assert(rate == rates[rate_index]);
    return rate_index == 0 ? "Game" : rate_index == 1 ? "Auto" : rate_keys[rate_index];
}

bool p4_menu_set_frame_rate(const char *key)
{
    for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); i++)
        if (!strcmp(key, rate_keys[i]))
        {
            rate_index = i;
            return true;
        }
    return false;
}

bool p4_menu_set_frame_rate_threshold(unsigned threshold)
{
    if (threshold < 10 || threshold > 90 || threshold % 10)
        return false;
    auto_threshold = threshold;
    return true;
}
static bool stalls_off;
bool pcsx_board_stalls(void)
{
    return !stalls_off;
}
static unsigned infos;
void p4_info(void)
{
    infos++;
}
/* game FOLDER holds the game while the card is stored. */
static unsigned holds, releases;
static bool hold_busy, held;
bool pcsx_control_hold(uint32_t timeout_ms)
{
    (void)timeout_ms;
    if (hold_busy)
        return false;
    holds++;
    held = true;
    return true;
}
void pcsx_control_release(void)
{
    assert(held);
    held = false;
    releases++;
}
void p4_game(const char *folder)
{
    assert(!folder || held);
    games++;
    snprintf(game_arg, sizeof(game_arg), "%s", folder ? folder : "(null)");
}
/* The SD card; tests clear it to check the commands that need it. */
static bool sd_ready = true;
static char sd_args[64];
bool p4_sd_ready(void)
{
    return sd_ready;
}
void p4_sd_command(const char *args)
{
    size_t used = strlen(sd_args);
    snprintf(sd_args + used, sizeof(sd_args) - used, "[%s]", args);
}
static unsigned state_requests, state_slot;
static bool state_load, state_busy;
uint32_t pcsx_control_request_state(bool load, unsigned slot, bool keep)
{
    /* Console requests do not keep their result. */
    assert(!keep);
    if (state_busy)
        return 0;
    state_requests++;
    state_slot = slot;
    state_load = load;
    return state_requests;
}
static unsigned reset_requests, screenshots, raw_screenshots, screen_crcs;
static int screenshot_result;
uint32_t pcsx_control_request_reset(void)
{
    if (state_busy)
        return 0;
    reset_requests++;
    return 100 + reset_requests;
}
static unsigned events;
static unsigned writers[2];
void pcsx_profile_disturb(enum pcsx_profile_disturbance event)
{
    events |= event;
}
void pcsx_profile_output_begin(bool screenshot)
{
    writers[screenshot]++;
    events |= screenshot ? PCSX_PROFILE_SCREENSHOT : PCSX_PROFILE_LOG;
}
void pcsx_profile_output_end(bool screenshot)
{
    assert(writers[screenshot]);
    writers[screenshot]--;
}
void mock_before_take(void)
{
    /* A writer is tracked before it can wait for the console mutex. */
    assert(writers[0] + writers[1] == 1);
}
esp_err_t p4_lcd_screenshot(bool deflate)
{
    screenshots++;
    raw_screenshots += !deflate;
    return screenshot_result;
}
esp_err_t p4_lcd_screen_crc(void)
{
    screen_crcs++;
    return ESP_OK;
}
static unsigned file_commands;
static char file_args[200];
void p4_file_command(const char *args)
{
    file_commands++;
    snprintf(file_args, sizeof(file_args), "%s", args);
}
/* The menu opens and closes with toggle and takes buttons while open. */
static bool menu_open, menu_busy, menu_screen;
static unsigned menu_closes, menu_statuses;
static uint16_t menu_buttons;
bool p4_menu_toggle(uint16_t buttons)
{
    if (menu_busy)
        return false;
    menu_open = !menu_open;
    menu_buttons = buttons;
    return true;
}
bool p4_menu_input(uint16_t buttons)
{
    if (menu_open)
        menu_buttons = buttons;
    return menu_open;
}
void p4_menu_close(void)
{
    menu_closes++;
    menu_open = false;
}
bool p4_menu_active(void)
{
    return menu_open;
}
bool p4_menu_screen_active(void)
{
    return menu_screen;
}
void p4_menu_tick(void)
{
}
void p4_menu_status(void)
{
    menu_statuses++;
}
/* The speaker volume, as the audio driver keeps it */
static bool speaker = true;
static int volume_db = -6;
static unsigned volume_calls;
bool p4_audio_volume(int steps, int *db)
{
    volume_calls++;
    if (!speaker)
        return false;
    volume_db += 3 * steps;
    volume_db = volume_db > 0 ? 0 : volume_db < -60 ? -60 : volume_db;
    *db = volume_db;
    return true;
}
/* Mute, as the audio driver keeps it */
static bool mute_state;
bool p4_audio_mute(int on, bool *state)
{
    if (!speaker)
        return false;
    if (on >= 0)
        mute_state = on;
    *state = mute_state;
    return true;
}
static bool audio_on = true;
static int audio_mode = 2;
static const char *const audio_modes[] = {"off", "rate", "wsola"};
bool p4_audio_set(int on, int stretch)
{
    if (!speaker)
        return false;
    audio_on = on >= 0 ? on : audio_on;
    audio_mode = stretch >= 0 ? stretch : audio_mode;
    return true;
}
bool p4_audio_state(bool *on, const char **stretch)
{
    if (!speaker)
        return false;
    *on = audio_on;
    *stretch = audio_modes[audio_mode];
    return true;
}
int p4_audio_stretch(const char *name)
{
    for (int i = 0; i < 3; i++)
        if (!strcmp(name, audio_modes[i]))
            return i;
    return -1;
}

static void reset(void)
{
    assert(!writers[0] && !writers[1]);
    uart_size = uart_calls = events = 0;
}

static int log_line(const char *format, ...)
{
    va_list args;
    int length;

    va_start(args, format);
    length = mock_vprintf(format, args);
    va_end(args);
    return length;
}

static void receive_text(const char *text)
{
    log_size = 0;
    logs[0] = '\0';
    events = 0;
    console_receive((const uint8_t *)text, strlen(text));
}

/* Sends one INPUT message; the log holds the lines it printed. */
static void receive(uint32_t sequence, uint16_t buttons, uint16_t command)
{
    uint8_t message[PCSX_SERIAL_MESSAGE_SIZE];

    pcsx_serial_write_input(message, sequence, 0, buttons, command);
    log_size = 0;
    logs[0] = '\0';
    events = 0;
    console_receive(message, sizeof(message));
}

static void test_serial(void)
{
    /* Earlier checks used the same mocks. */
    unsigned status0 = statuses, shot0 = screenshots, crc0 = screen_crcs;

    pcsx_serial_parser_init(&parser);

    /* Text commands keep working, also around binary messages. */
    receive_text("status\n");
    assert(statuses == status0 + 1 && events == PCSX_PROFILE_COMMAND);
    receive_text("screenshot\r\nscreencrc\n");
    assert(screenshots == shot0 + 1 && screen_crcs == crc0 + 1 && !logs[0] && !raw_screenshots);
    receive_text("screenshot raw\n");
    assert(screenshots == shot0 + 2 && raw_screenshots == 1);
    shot0++;
    receive_text("resume\n");
    assert(running == 1);
    state_busy = false;
    receive_text("load 4\n");
    assert(state_load && state_slot == 4 && !logs[0]);
    receive_text("sto");
    receive(1, PCSX_SERIAL_START, 0);
    assert(!logs[0] && !events && pcsx_serial_buttons() == PCSX_SERIAL_START);
    receive_text("p\n");
    assert(running == 0);
    /* file commands get the text after "file"; names may have spaces. */
    receive_text("file ls states/ps1/Mr. Driller (USA)\n");
    assert(file_commands == 1 && !strcmp(file_args, "ls states/ps1/Mr. Driller (USA)"));
    receive_text("file\n");
    assert(file_commands == 2 && !file_args[0]);
    receive_text("files\n");
    assert(file_commands == 2);

    /* Buttons only: no log line and no profiling mark. */
    receive(2, PCSX_SERIAL_A | PCSX_SERIAL_RIGHT, 0);
    assert(!logs[0] && !events && pcsx_serial_buttons() == (PCSX_SERIAL_A | PCSX_SERIAL_RIGHT));
    now_us += PCSX_SERIAL_HOLD_US + 1;
    assert(!pcsx_serial_buttons());

    state_busy = false;
    unsigned requests = state_requests;
    receive(3, PCSX_SERIAL_B, PCSX_SERIAL_COMMAND_SAVE_STATE | 3 << 8);
    assert(!strcmp(logs, "I SERIAL seq=3 command=save slot=3 result=queued\n"));
    assert(state_requests == requests + 1 && !state_load && state_slot == 3);
    assert(events == PCSX_PROFILE_COMMAND && pcsx_serial_buttons() == PCSX_SERIAL_B);
    receive(4, 0, PCSX_SERIAL_COMMAND_LOAD_STATE | 9 << 8);
    assert(!strcmp(logs, "I SERIAL seq=4 command=load slot=9 result=queued\n"));
    assert(state_load && state_slot == 9 && !pcsx_serial_buttons());
    receive(5, 0, PCSX_SERIAL_COMMAND_LOAD_STATE | 11 << 8);
    assert(!strcmp(logs, "I SERIAL seq=5 command=load slot=11 result=invalid\n"));
    assert(state_requests == requests + 2);
    /* Slot 10 is the auto slot. */
    receive(5, 0, PCSX_SERIAL_COMMAND_SAVE_STATE | 10 << 8);
    assert(!strcmp(logs, "I SERIAL seq=5 command=save slot=10 result=queued\n"));
    assert(state_requests == requests + 3 && !state_load && state_slot == 10);
    requests++;

    /* Save, load and reset share one pending request. */
    state_busy = true;
    receive(6, 0, PCSX_SERIAL_COMMAND_SAVE_STATE);
    assert(!strcmp(logs, "I SERIAL seq=6 command=save slot=0 result=busy\n"));
    receive(7, 0, PCSX_SERIAL_COMMAND_RESET);
    assert(!strcmp(logs, "I SERIAL seq=7 command=reset slot=0 result=busy\n"));
    state_busy = false;
    receive(8, 0, PCSX_SERIAL_COMMAND_RESET);
    assert(!strcmp(logs, "I SERIAL seq=8 command=reset slot=0 result=queued\n"));
    assert(reset_requests == 1 && state_requests == requests + 2);

    receive(9, 0, PCSX_SERIAL_COMMAND_STATUS);
    assert(statuses == status0 + 2 && !strcmp(logs,
            "I Volume: -6 dB\nI SERIAL seq=9 command=status slot=0 result=done\n"));
    receive(10, 0, PCSX_SERIAL_COMMAND_RESUME);
    assert(running == 1 && !strcmp(logs, "I SERIAL seq=10 command=resume slot=0 result=done\n"));
    receive(11, 0, PCSX_SERIAL_COMMAND_STOP);
    assert(running == 0 && !strcmp(logs, "I SERIAL seq=11 command=stop slot=0 result=done\n"));
    receive(12, 0, PCSX_SERIAL_COMMAND_SCREENSHOT);
    assert(screenshots == shot0 + 2 && raw_screenshots == 1 && !strcmp(logs, "I SERIAL seq=12 command=screenshot slot=0 result=done\n"));
    screenshot_result = -1;
    receive(13, 0, PCSX_SERIAL_COMMAND_SCREENSHOT);
    assert(!strcmp(logs, "I SERIAL seq=13 command=screenshot slot=0 result=failed\n"));
    /* HOME toggles the menu, which then takes the buttons; a status adds its
       line, and a resume or measure closes it first. */
    receive(14, PCSX_SERIAL_SELECT, PCSX_SERIAL_COMMAND_HOME);
    assert(!strcmp(logs, "I SERIAL seq=14 command=home slot=0 result=done\n"));
    assert(menu_open && menu_buttons == PCSX_SERIAL_SELECT);
    receive(20, PCSX_SERIAL_RIGHT, 0);
    assert(menu_buttons == PCSX_SERIAL_RIGHT && !pcsx_serial_buttons() && !logs[0]);
    unsigned menu_status0 = menu_statuses, closes0 = menu_closes;
    receive(21, 0, PCSX_SERIAL_COMMAND_STATUS);
    receive_text("status\n");
    assert(menu_statuses == menu_status0 + 2);
    running = 0;
    receive(22, 0, PCSX_SERIAL_COMMAND_RESUME);
    assert(!menu_open && menu_closes == closes0 + 1 && running == 1);
    receive(23, 0, PCSX_SERIAL_COMMAND_HOME);
    receive_text("resume\n");
    assert(!menu_open && menu_closes == closes0 + 2);
    receive(24, 0, PCSX_SERIAL_COMMAND_HOME);
    measure_busy = false;
    receive_text("measure 1 2\n");
    assert(!menu_open && menu_closes == closes0 + 3);
    receive(25, 0, PCSX_SERIAL_COMMAND_HOME);
    receive(26, 0, PCSX_SERIAL_COMMAND_HOME);
    assert(!menu_open && menu_closes == closes0 + 3);
    receive(27, PCSX_SERIAL_UP, 0);
    assert(pcsx_serial_buttons() == PCSX_SERIAL_UP);
    menu_busy = true;
    receive(28, 0, PCSX_SERIAL_COMMAND_HOME);
    assert(!strcmp(logs, "I SERIAL seq=28 command=home slot=0 result=busy\n") && !menu_open);
    menu_busy = false;
    receive(4294967295u, 0, 200 | 1 << 8);
    assert(!strcmp(logs, "I SERIAL seq=4294967295 command=200 slot=1 result=unsupported\n"));
    assert(events == PCSX_PROFILE_COMMAND);

    /* Volume by 3 dB from the console and the serial input */
    receive_text("volume\n");
    assert(!strcmp(logs, "I Volume: -6 dB\n") && events == PCSX_PROFILE_COMMAND);
    receive_text("volume +\nvolume -\nvolume -\n");
    assert(!strcmp(logs, "I Volume: -3 dB\nI Volume: -6 dB\nI Volume: -9 dB\n"));
    unsigned calls = volume_calls;
    receive_text("volume+\nvolumes\nvolume  +\n");
    assert(volume_calls == calls && !logs[0]);
    /* Mute from the console; the volume stays */
    receive_text("mute\nmute on\nmute\nmute off\n");
    assert(!strcmp(logs, "I Mute: off\nI Mute: on\nI Mute: on\nI Mute: off\n") && !mute_state);
    receive_text("mute  on\nmuteon\nmute yes\n");
    assert(!logs[0] && !mute_state && volume_calls == calls);
    receive(30, 0, PCSX_SERIAL_COMMAND_VOLUME_UP);
    assert(!strcmp(logs, "I Volume: -6 dB\nI SERIAL seq=30 command=volume_up slot=0 result=done\n"));
    receive(31, 0, PCSX_SERIAL_COMMAND_VOLUME_DOWN);
    assert(!strcmp(logs, "I Volume: -9 dB\nI SERIAL seq=31 command=volume_down slot=0 result=done\n"));
    assert(events == PCSX_PROFILE_COMMAND);
    speaker = false;
    receive(32, 0, PCSX_SERIAL_COMMAND_VOLUME_UP);
    assert(!strcmp(logs, "W Volume: no speaker\n"
            "I SERIAL seq=32 command=volume_up slot=0 result=unsupported\n"));
    receive_text("volume\n");
    assert(!strcmp(logs, "W Volume: no speaker\n"));
    receive_text("mute on\n");
    assert(!strcmp(logs, "W Mute: no speaker\n") && !mute_state);
    receive_text("audio\n");
    assert(!strcmp(logs, "W Audio: no speaker\n"));
    /* Status adds the volume, or that there is no speaker. */
    receive(33, 0, PCSX_SERIAL_COMMAND_STATUS);
    assert(!strcmp(logs, "I Volume: no speaker\nI SERIAL seq=33 command=status slot=0 "
            "result=done\n"));
    speaker = true;

    /* Speaker on or off and the stretch */
    receive_text("audio\n");
    assert(!strcmp(logs, "I Audio: on, stretch wsola\n"));
    receive_text("audio off\naudio stretch rate\n");
    assert(!strcmp(logs, "I Audio: off, stretch wsola\nI Audio: off, stretch rate\n"));
    receive_text("audio on\naudio stretch off\n");
    assert(!strcmp(logs, "I Audio: on, stretch rate\nI Audio: on, stretch off\n"));
    assert(audio_on && audio_mode == 0);
    receive_text("audio stretch\naudio stretch fast\naudio x\n");
    assert(!strcmp(logs, "W Use audio [on|off|stretch wsola|rate|off]\n"
            "W Use audio [on|off|stretch wsola|rate|off]\n"
            "W Use audio [on|off|stretch wsola|rate|off]\n") && audio_mode == 0);
    receive_text("audios\n");
    assert(!logs[0]);

    /* Rule pins for measurements */
    receive_text("rule\n");
    assert(!strcmp(logs, "I Rules: prefetch auto\n"));
    receive_text("rule prefetch on\n");
    assert(!strcmp(logs, "I Rules: prefetch on\n") && rule_pins[PCSX_RULE_PREFETCH] == 1);
    receive_text("rule prefetch\nrule prefetch maybe\nrule copies off\n");
    assert(!strcmp(logs, "W Use rule [prefetch on|off|auto]\n"
            "W Use rule [prefetch on|off|auto]\n"
            "W Use rule [prefetch on|off|auto]\n") && rule_pins[PCSX_RULE_PREFETCH] == 1);
    receive_text("rule prefetch auto\n");
    assert(!strcmp(logs, "I Rules: prefetch auto\n") && rule_pins[PCSX_RULE_PREFETCH] == -1);
    receive_text("rules\n");
    assert(!logs[0]);

    /* A header with an unsupported field is reported once. */
    uint8_t message[PCSX_SERIAL_MESSAGE_SIZE];
    pcsx_serial_write_input(message, 15, 0, 0, 0);
    message[5] = 2;
    log_size = 0;
    console_receive(message, sizeof(message));
    assert(!strcmp(logs, "W SERIAL rejected reason=version\n"));
}

/* Without the SD card, file, game and state commands, serial save and load,
   and HOME are refused; sd, status and the other commands still run. */
static void test_card(void)
{
    unsigned files = file_commands, game_count = games, requests = state_requests;
    unsigned status0 = statuses;
    bool open = menu_open;

    pcsx_serial_parser_init(&parser);
    sd_ready = false;
    state_busy = false;
    receive_text("file ls\ngame\ngame GT2\nload 3\nsave\n");
    assert(!strcmp(logs, "W SD card unavailable\nW SD card unavailable\n"
            "W SD card unavailable\nW SD card unavailable\nW SD card unavailable\n"));
    assert(file_commands == files && games == game_count && state_requests == requests);
    receive_text("save 10\n");
    assert(!strcmp(logs, "W Use save [0-9|auto] or load [0-9|auto]\n"));
    receive(40, 0, PCSX_SERIAL_COMMAND_LOAD_STATE | 2 << 8);
    assert(!strcmp(logs, "I SERIAL seq=40 command=load slot=2 result=busy\n"));
    receive(41, 0, PCSX_SERIAL_COMMAND_SAVE_STATE);
    assert(!strcmp(logs, "I SERIAL seq=41 command=save slot=0 result=busy\n"));
    receive(42, 0, PCSX_SERIAL_COMMAND_HOME);
    assert(!strcmp(logs, "I SERIAL seq=42 command=home slot=0 result=busy\n"));
    assert(state_requests == requests && menu_open == open);
    receive(43, 0, PCSX_SERIAL_COMMAND_STATUS);
    receive_text("status\n");
    assert(statuses == status0 + 2);

    /* sd and sd ARGS go to the board; other words do not. */
    sd_args[0] = '\0';
    receive_text("sd\nsd retry\nsdx\nsd  x\n");
    assert(!strcmp(sd_args, "[][retry][ x]") && !logs[0]);

    sd_ready = true;
    receive_text("file ls\ngame GT2\nload 3\n");
    assert(file_commands == files + 1 && games == game_count + 1);
    assert(state_requests == requests + 1 && state_load && state_slot == 3 && !logs[0]);
    receive(44, 0, PCSX_SERIAL_COMMAND_HOME);
    assert(menu_open != open);
}

int main(void)
{
    assert(state_command("save") && state_requests == 1 && !state_load && state_slot == 0);
    assert(state_command("load 9") && state_requests == 2 && state_load && state_slot == 9);
    assert(state_command("save 0") && state_requests == 3 && !state_load && state_slot == 0);
    assert(state_command("load auto") && state_requests == 4 && state_load && state_slot == 10);
    assert(!state_command("status"));
    const char *invalid[] = {"save ", "save 10", "load -1", "load 1x", "save2", "load  0",
        "save Auto", "load auto ", "saveauto", "load  auto"};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
        assert(state_command(invalid[i]) && state_requests == 4);
    state_busy = true;
    assert(state_command("load") && state_requests == 4);

    /* Before start, output goes through stdio. */
    assert(p4_console_printf("early\n") == 6);
    assert(!uart_calls);

    p4_console_start();
    assert(mock_vprintf == console_vprintf);

    /* Log lines and screenshot data mark a profiling range. */
    reset();
    log_line("log\n");
    assert(events == PCSX_PROFILE_LOG);
    reset();
    p4_console_printf("SS\n");
    assert(events == PCSX_PROFILE_SCREENSHOT);
    reset();
#if CONFIG_ESP_CONSOLE_SECONDARY_NONE
    char text[LINE_BYTES + 1];

    assert(p4_console_printf("first\nsecond\n") == 13);
    assert(uart_calls == 1 && uart_size == 15);
    assert(!memcmp(uart, "first\r\nsecond\r\n", 15));

    /* Base64 lines: 57 bytes per line, padded at the end. */
    reset();
    uint8_t data[59];
    for (unsigned i = 0; i < sizeof(data); i++)
        data[i] = i * 7;
    p4_console_base64("FD", data, sizeof(data));
    assert(uart_calls == 2 && uart_size == 81 + 9);
    assert(!memcmp(uart, "FD AAcOFRwjKjE4P0ZNVFtiaXB3foWMk5qhqK+2vcTL0tng5+71/AMKERgfJi00O0JJUFdeZWxzeoGI\r\n", 81));
    assert(!memcmp(uart + 81, "FD j5Y=\r\n", 9));
    assert(events == PCSX_PROFILE_SCREENSHOT);

    /* A message sleeps only until it fits, one tick at a time. */
    reset();
    tx_waits = 0;
    tx_room = 15 + TX_MARGIN;
    assert(p4_console_printf("first\nsecond\n") == 13);
    assert(!tx_waits && uart_size == 15);
    reset();
    tx_room = 15 + TX_MARGIN - 1;
    assert(p4_console_printf("first\nsecond\n") == 13);
    assert(tx_waits == 1 && uart_calls == 1 && uart_size == 15);
    reset();
    tx_waits = tx_room = 0;
    assert(p4_console_printf("first\nsecond\n") == 13);
    assert(tx_waits == 1 && uart_size == 15);
    tx_room = 4096;

    reset();
    assert(log_line("%s %d", "no newline", 7) == 12);
    assert(uart_calls == 1 && uart_size == 12 && !memcmp(uart, "no newline 7", 12));

    /* Longest message written directly, all newlines. */
    reset();
    memset(text, '\n', LINE_BYTES - 1);
    text[LINE_BYTES - 1] = '\0';
    assert(p4_console_printf("%s", text) == LINE_BYTES - 1);
    assert(uart_calls == 1 && uart_size == 2 * (LINE_BYTES - 1));
    assert(!memcmp(uart, "\r\n\r\n", 4) && !memcmp(uart + uart_size - 2, "\r\n", 2));

    /* Longer messages go through stdio. */
    reset();
    memset(text, 'x', LINE_BYTES);
    text[LINE_BYTES] = '\0';
    assert(log_line("%s", text) == LINE_BYTES);
    assert(!uart_calls);
#else
    reset();
    assert(p4_console_printf("first\nsecond\n") == 13);
    assert(log_line("%s\n", "line") == 5);
    assert(!uart_calls);
#endif
    /* measure WARMUP FRAMES resumes the game; anything else only warns. */
    events = 0;
    command_line("measure 256 1024");
    assert(measures == 1 && measure_args[0] == 256 && measure_args[1] == 1024);
    assert(running == 1 && events == PCSX_PROFILE_COMMAND);
    const char *bad[] = {"measure", "measure 256", "measure 256 ", "measure -1 5",
        "measure 1 2 3", "measure x 5", "measure 5  6", "measure 4294967296 1"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        running = -1;
        mock_warnings = 0;
        command_line(bad[i]);
        assert(measures == 1 && running == -1 && mock_warnings == 1);
    }
    command_line("measure 0 0");
    measure_busy = true;
    command_line("measure 0 5");
    assert(measures == 1 && running == -1 && mock_warnings == 3);
    command_line("measure 4294967295 1");
    assert(mock_warnings == 4);
    /* A range uses Game. */
    measure_busy = false;
    rate_index = 4;
    log_size = 0;
    command_line("measure 1 2");
    assert(measures == 2 && strstr(logs, "I Frame Rate is Game for the range\n"));
    rate_index = 0;
    assert(!strstr(logs, "stalls"));
    /* Stalls stay as chosen in a range; measure says when they are off. */
    stalls_off = true;
    log_size = 0;
    command_line("measure 1 2");
    assert(measures == 3 && strstr(logs, "I CPU stalls are off\n")
            && !strstr(logs, "Frame Rate"));
    stalls_off = false;

    assert(!rate_index && auto_threshold == 50);
    log_size = 0;
    command_line("framerate");
    assert(strstr(logs, "I Frame Rate: Game\n"));
    const char *choices[] = {"auto", "60", "45", "30", "24", "20", "game"};
    for (unsigned i = 0; i < sizeof(choices) / sizeof(choices[0]); i++)
    {
        char command[24];
        snprintf(command, sizeof(command), "framerate %s", choices[i]);
        command_line(command);
        assert(!strcmp(rate_keys[rate_index], choices[i]));
    }
    log_size = 0;
    command_line("framerate threshold");
    assert(strstr(logs, "I Auto Threshold: 50%\n"));
    log_size = 0;
    command_line("framerate threshold 70");
    assert(auto_threshold == 70 && strstr(logs, "I Auto Threshold: 70%\n"));
    const char *invalid_rate[] = {"framerate off", "framerate 59", "framerate 45 30",
        "framerate threshold 75", "framerate threshold 90 50", "framerate threshold 100",
        "framerate threshold "};
    for (unsigned i = 0; i < sizeof(invalid_rate) / sizeof(invalid_rate[0]); i++)
    {
        mock_warnings = 0;
        command_line(invalid_rate[i]);
        assert(!rate_index && auto_threshold == 70 && mock_warnings == 1);
    }

    /* game, game FOLDER (with spaces) and game -. */
    command_line("game");
    assert(games == 1 && !strcmp(game_arg, "(null)"));
    command_line("game Gran Turismo 2 - Arcade Mode [NTSC-U] [SCUS-94455]");
    assert(games == 2 && !strcmp(game_arg, "Gran Turismo 2 - Arcade Mode [NTSC-U] [SCUS-94455]"));
    command_line("game -");
    assert(games == 3 && !strcmp(game_arg, "-"));
    command_line("games");
    assert(games == 3);
    command_line("game keep GT2");
    assert(games == 4 && !strcmp(game_arg, "keep GT2"));
    assert(holds == 3 && releases == 3 && !held);
    hold_busy = true;
    log_size = 0;
    command_line("game GT2");
    assert(games == 4 && strstr(logs, "W Game busy\n"));
    hold_busy = false;
    /* While a menu screen runs, only the list works. */
    menu_screen = true;
    command_line("game T3");
    assert(games == 4 && holds == 3 && strstr(logs, "Game change busy: a menu screen is open"));
    command_line("game");
    assert(games == 5);
    menu_screen = false;
    command_line("info");
    assert(infos == 1);

    /* Existing text commands. */
    command_line("status");
    command_line("stop");
    assert(statuses == 1 && running == 0);
    command_line("resume");
    assert(running == 1);
    state_busy = false;
    command_line("load 2");
    assert(state_load && state_slot == 2);
    test_serial();
    test_card();
    puts("console OK");
    return 0;
}
