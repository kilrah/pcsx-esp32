/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The console task with the real menu, the P4C5 touch driver and its board
   hooks: touch-only menu control without serial bytes, key repeat, serial
   and touch buttons apart, cancellation at menu open and close, settings.
   Time advances in 4 ms steps: the touch task runs each 8 ms and the console
   each 20 ms, as on the board. */

#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

static int64_t now_us = 1000000;
int64_t esp_timer_get_time(void)
{
    return now_us;
}

#include "p4_console.c"
#include "p4_i2c.h"
#include "p4_ui.h"
#include "p4_dsi_overlay.h"
#include "p4_dsi_pad.h"
#include "p4_dsi_touch.h"

void touch_poll(void);
void touch_exit(void);

vprintf_like_t mock_vprintf;
int mock_mutex;
static char last_log[200];

void mock_log(char level, const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vsnprintf(last_log, sizeof(last_log), format, args);
    va_end(args);
}

void mock_before_take(void)
{
}

int uart_write_bytes(int port, const void *data, size_t size)
{
    return size;
}

int uart_get_tx_buffer_free_size(int port, size_t *size)
{
    *size = 4096;
    return 0;
}

void vTaskDelay(unsigned ticks)
{
}

void pcsx_sleep_us(uint32_t us)
{
}

/* The run state and the request queue */
static bool running = true;
static unsigned stops;
void pcsx_control_set_running(bool value)
{
    running = value;
    stops += !value;
}
bool pcsx_control_running(void)
{
    return running;
}
void pcsx_control_status(void)
{
}
bool pcsx_control_hold(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return true;
}
void pcsx_control_release(void)
{
}
void pcsx_control_pin_rule(enum pcsx_control_rule rule, int pin)
{
}
int pcsx_control_rule_pin(enum pcsx_control_rule rule)
{
    return -1;
}
uint32_t pcsx_control_request_state(bool load, unsigned slot, bool keep)
{
    return 0;
}
uint32_t pcsx_control_request_reset(void)
{
    return 0;
}
bool pcsx_control_result(uint32_t ticket, esp_err_t *result)
{
    return false;
}
bool pcsx_profile_measure(uint32_t warmup, uint32_t frames)
{
    return false;
}
bool pcsx_profile_quiet(void)
{
    return false;
}
void pcsx_profile_disturb(enum pcsx_profile_disturbance event)
{
}
void pcsx_profile_output_begin(bool screenshot)
{
}
void pcsx_profile_output_end(bool screenshot)
{
}

/* Card, files, LCD and speaker */
void p4_info(void)
{
}
void p4_game(const char *folder)
{
}
bool p4_sd_ready(void)
{
    return true;
}
void p4_sd_command(const char *args)
{
}
esp_err_t p4_lcd_screenshot(bool deflate)
{
    return ESP_OK;
}
esp_err_t p4_lcd_screen_crc(void)
{
    return ESP_OK;
}
void p4_file_command(const char *args)
{
}
int p4_game_folders(char (*names)[P4_GAME_NAME], int max)
{
    return 0;
}
const char *p4_game_path(void)
{
    return "/sdcard/roms/Game/Game.cue";
}
long p4_state_size(unsigned slot)
{
    return -1;
}
size_t p4_state_picture_bytes(void)
{
    return 16;
}
const uint8_t *p4_state_picture(unsigned slot, uint8_t *work)
{
    return NULL;
}
void p4_game_change(const char *folder, void (*notice)(const char *message))
{
}
esp_err_t p4_lcd_menu_open(uint16_t *saved)
{
    memset(saved, 0, (size_t)p4_ui_width() * p4_ui_height() * 2);
    return ESP_OK;
}
esp_err_t p4_lcd_menu_present(const uint16_t *picture)
{
    return ESP_OK;
}
void p4_lcd_menu_close(const uint16_t *saved)
{
}
void *heap_caps_malloc(size_t size, unsigned caps)
{
    return malloc(size);
}
/* Pad pictures that are allocated (heap_caps_aligned_alloc) */
static void *art_ptrs[64];
static unsigned art_live;
void heap_caps_free(void *p)
{
    for (unsigned i = 0; p && i < 64; i++)
        if (art_ptrs[i] == p)
        {
            art_ptrs[i] = NULL;
            art_live--;
        }
    free(p);
}
bool p4_audio_volume(int steps, int *db)
{
    return false;
}
bool p4_audio_mute(int on, bool *state)
{
    return false;
}
void pcsx_board_panel_info(struct pcsx_panel *panel)
{
    *panel = (struct pcsx_panel){.width = 800, .height = 480};
}
bool p4_audio_set(int on, int stretch)
{
    return false;
}
bool p4_audio_state(bool *on, const char **stretch)
{
    return false;
}
int p4_audio_stretch(const char *name)
{
    return -1;
}

/* The LCD side of the pad */
static unsigned pad_changes;
void p4_dsi_lcd_pad_changed(void)
{
    pad_changes++;
}
esp_err_t p4_dsi_lcd_blend_crop(uint16_t *frame, const struct p4_dsi_overlay_crop *crop,
        unsigned width, unsigned height, unsigned x, unsigned y, unsigned opacity)
{
    return ESP_OK;
}
esp_err_t p4_dsi_lcd_blend_source(uint16_t *frame, unsigned pic_w, unsigned pic_h, size_t bytes,
        const struct p4_dsi_overlay_crop *crop, unsigned width, unsigned height, unsigned x,
        unsigned y, unsigned opacity)
{
    assert(crop->x + width <= crop->pitch && crop->y + height <= crop->rows);
    assert(x + width <= pic_w && y + height <= pic_h && (size_t)pic_w * pic_h * 2 <= bytes);
    return ESP_OK;
}
esp_err_t p4_dsi_lcd_pad_scale(const uint32_t *small, unsigned small_w, unsigned small_h,
        const struct p4_pad_rect *r, uint32_t *strip)
{
    return ESP_OK;
}
uint32_t *p4_lcd_menu_layer(uint16_t **background)
{
    *background = NULL;
    return NULL;
}
/* Pad pictures: bytes allocated, and a limit that makes later ones fail */
static size_t art_bytes, art_limit = SIZE_MAX;
void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps)
{
    if (art_bytes + size > art_limit)
        return NULL;
    void *p = malloc(size);
    for (unsigned i = 0; i < 64; i++)
        if (!art_ptrs[i])
        {
            art_ptrs[i] = p;
            break;
        }
    art_bytes += size;
    art_live++;
    return p;
}

/* The settings file: the pad keys only */
static char setting_pad[8], setting_opacity[8];
static unsigned setting_reads, setting_writes;
static bool setting_fails;
bool p4_setting_get(const char *key, char *value, size_t size)
{
    const char *text = !strcmp(key, "virtual_pad") ? setting_pad
            : !strcmp(key, "virtual_pad_opacity") ? setting_opacity : "";
    setting_reads += text[0] != '\0' || !strncmp(key, "virtual_pad", 11);
    if (!text[0] || strlen(text) >= size)
        return false;
    strcpy(value, text);
    return true;
}
bool p4_setting_set(const char *key, const char *value)
{
    char *text = !strcmp(key, "virtual_pad") ? setting_pad
            : !strcmp(key, "virtual_pad_opacity") ? setting_opacity : NULL;
    setting_writes++;
    if (setting_fails || !text)
        return false;
    snprintf(text, 8, "%s", value);
    return true;
}

/* The shared bus and the ST7123 */
static int bus_users, device_result;
static uint8_t report[4 + 5 * 7];
static esp_err_t read_result;
esp_err_t p4_i2c_acquire(i2c_master_bus_handle_t *bus)
{
    bus_users++;
    *bus = (i2c_master_bus_handle_t)&bus_users;
    return ESP_OK;
}
void p4_i2c_release(void)
{
    bus_users--;
}
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
        const i2c_device_config_t *config, i2c_master_dev_handle_t *device)
{
    assert(config->device_address == 0x55);
    *device = device_result ? NULL : (i2c_master_dev_handle_t)&device_result;
    return device_result;
}
esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t device)
{
    return ESP_OK;
}
static unsigned contact_reads;

esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t device, const uint8_t *write,
        size_t write_size, uint8_t *read, size_t read_size, int timeout)
{
    static const uint8_t info[5] = {480 >> 8, 480 & 255, 800 >> 8, 800 & 255, 5};
    unsigned reg = write[0] << 8 | write[1];

    if (reg == 0x05)
        memcpy(read, info, read_size);
    else if (reg == 0)
        read[0] = 7;
    else
    {
        /* The header at 0x10, the contacts from 0x14 */
        assert((reg == 0x10 && read_size == 4) || (reg == 0x14 && read_size == sizeof(report) - 4));
        memcpy(read, report + reg - 0x10, read_size);
        contact_reads += reg == 0x14;
    }
    return read_result;
}

/* Contacts in landscape panel pixels; none ends the list. */
static void contacts(unsigned count, ...)
{
    va_list args;

    memset(report, 0, sizeof(report));
    report[0] = 8;
    va_start(args, count);
    for (unsigned i = 0; i < count; i++)
    {
        unsigned x = va_arg(args, unsigned), y = va_arg(args, unsigned);
        uint8_t *p = report + 4 + i * 7;
        unsigned raw_x = y, raw_y = 799 - x;
        p[0] = 0x80 | raw_x >> 8;
        p[1] = raw_x;
        p[2] = raw_y >> 8;
        p[3] = raw_y;
    }
    va_end(args);
}

#define RELEASE() contacts(0)

/* Runs the touch task and the console task for ms milliseconds. */
static void run(unsigned ms)
{
    for (unsigned t = 0; t < ms; t += 4)
    {
        now_us += 4000;
        if (now_us / 1000 % 8 == 0)
            touch_poll();
        if (now_us / 1000 % 20 == 0)
        {
            bool touch = p4_board_virtual_pad_available();
#if CONFIG_PCSX_P4_USB_PAD
            touch |= p4_usb_pad_active();
#endif
            if (touch)
                touch_input();
            p4_menu_tick();
        }
    }
}

#if CONFIG_PCSX_P4_USB_PAD
/* A fake USB pad: held buttons and presses since the console's last read */
static uint32_t usb_held, usb_presses;
static bool usb_open;

uint32_t p4_usb_pad_read(void)
{
    return usb_held;
}

uint32_t p4_usb_pad_pressed(void)
{
    uint32_t pressed = usb_presses;

    usb_presses = 0;
    return pressed;
}

bool p4_usb_pad_active(void)
{
    return usb_open;
}

static void usb_pad(uint32_t buttons)
{
    usb_presses |= buttons & ~usb_held;
    usb_held = buttons;
}

/* usb_pad_buttons() and p4_board_usb_pad_cancel() of p4_board.c */
#include <stdatomic.h>
#include "board_usb_pad.inc"
#else
/* Without a USB pad */
static int usb_pad_buttons(void)
{
    return 0;
}
#endif

/* The game's buttons, as pcsx_board_input() reads them */
static int game_input(void)
{
    int buttons = pcsx_serial_buttons();

    if (!p4_menu_touch_blocked())
        buttons |= p4_board_virtual_input() & 0xffff;
    return buttons | usb_pad_buttons();
}

static void serial(uint16_t buttons, uint16_t command)
{
    static uint32_t sequence;
    uint8_t message[PCSX_SERIAL_MESSAGE_SIZE];

    pcsx_serial_write_input(message, ++sequence, 0, buttons, command);
    console_receive(message, sizeof(message));
}

/* The cursor's item while the menu is open */
static const char *item(void)
{
    static char name[40];

    last_log[0] = '\0';
    p4_menu_status();
    const char *start = strstr(last_log, "item=");
    assert(start);
    start += 5;
    size_t length = strstr(start, " slot=") - start;
    snprintf(name, sizeof(name), "%.*s", (int)length, start);
    return name;
}

/* A short tap of serial buttons in the menu */
static void press(uint16_t buttons)
{
    serial(buttons, 0);
    serial(0, 0);
}

#define MENU_X 400
#define MENU_Y 20
#define DOWN_X 108
#define DOWN_Y 426
#define CROSS_X 684
#define CROSS_Y 415
#define CIRCLE_X 748
#define CIRCLE_Y 351

/* Without the panel: unavailable, no pad settings read or written, the
   items hidden, the read wait as before. */
static void check_unavailable(void)
{
    device_result = ESP_FAIL;
    p4_board_virtual_pad_init();
    assert(!p4_board_virtual_pad_available() && bus_users == 0);
    strcpy(setting_pad, "on");
    p4_menu_init();
    assert(!setting_reads && !p4_board_virtual_pad_enabled());
    serial(0, PCSX_SERIAL_COMMAND_HOME);
    assert(p4_menu_active());
    press(PCSX_SERIAL_UP);
    assert(!strcmp(item(), "Settings"));
    press(PCSX_SERIAL_A);
    press(PCSX_SERIAL_UP);
    assert(!strcmp(item(), "Interlace"));
    serial(0, PCSX_SERIAL_COMMAND_HOME);
    assert(!p4_menu_active());
    p4_menu_upkeep();
    assert(!setting_writes && !strcmp(setting_pad, "on"));
}

static void check_init(void)
{
    device_result = ESP_OK;
    p4_board_virtual_pad_init();
    assert(p4_board_virtual_pad_available() && bus_users == 1);
    strcpy(setting_opacity, "30");
    p4_menu_init();
    assert(setting_reads == 2);
    assert(p4_board_virtual_pad_enabled() && p4_board_virtual_pad_opacity() == 25);
    RELEASE();
    run(40);
    p4_menu_upkeep();
    assert(!setting_writes);
    /* Polls instead of waiting for serial bytes */
    assert(touch_wait() == pdMS_TO_TICKS(TOUCH_POLL_MS));
    p4_board_set_virtual_pad(false);
    assert(touch_wait() == pdMS_TO_TICKS(TOUCH_IDLE_MS));
    p4_board_set_virtual_pad(true);
    run(40);
}

/* Visible: several contacts at once; an invalid report releases them. */
static void check_contacts(void)
{
    contacts(3, DOWN_X, DOWN_Y, CROSS_X, CROSS_Y, 30, 180);
    run(16);
    assert(game_input() == (PCSX_SERIAL_DOWN | PCSX_SERIAL_B | PCSX_SERIAL_L));
    report[0] = 0x88;
    run(16);
    assert(!game_input());
    contacts(1, CROSS_X, CROSS_Y);
    run(40);
    assert(!game_input());
    RELEASE();
    run(16);
    contacts(1, CROSS_X, CROSS_Y);
    run(16);
    assert(game_input() == PCSX_SERIAL_B);
    RELEASE();
    run(16);
    read_result = ESP_FAIL;
    contacts(1, CROSS_X, CROSS_Y);
    run(100);
    assert(!game_input());
    read_result = ESP_OK;
    RELEASE();
    run(100);
    /* No contacts flag: the header only */
    memset(report, 0, sizeof(report));
    unsigned reads = contact_reads;
    run(40);
    assert(contact_reads == reads && !game_input());
    RELEASE();
    run(16);
    assert(contact_reads > reads);
}

/* Without serial bytes: Menu opens; the held contact does not close it
   again; a tap shorter than the console's poll closes it. */
static void check_menu_touch(void)
{
    unsigned stopped = stops;

    contacts(1, MENU_X, MENU_Y);
    run(200);
    assert(p4_menu_active() && !running && stops == stopped + 1);
    assert(!game_input() && p4_menu_touch_blocked());
    RELEASE();
    run(40);
    assert(p4_menu_active());
    while (now_us / 1000 % 20 != 4)
        run(4);
    contacts(1, MENU_X, MENU_Y);
    run(8);
    RELEASE();
    run(4);
    assert(p4_menu_active());
    run(8);
    assert(!p4_menu_active() && running && !p4_menu_touch_blocked());
    run(40);
}

/* A held touch direction repeats in the menu. */
static void check_repeat(void)
{
    contacts(1, MENU_X, MENU_Y);
    run(40);
    RELEASE();
    run(40);
    assert(p4_menu_active() && !strcmp(item(), "Resume"));
    contacts(1, DOWN_X, DOWN_Y);
    run(40);
    assert(!strcmp(item(), "Slot") && !game_input());
    run(200);
    assert(!strcmp(item(), "Slot"));
    run(100);
    assert(!strcmp(item(), "Save State"));
    run(80);
    assert(!strcmp(item(), "Load State"));
    RELEASE();
    run(200);
    assert(!strcmp(item(), "Load State"));
}

/* Serial buttons expire alone, 500 ms after their message; touch polls do
   not extend them, in the menu or in the game. */
static void check_serial_expiry(void)
{
    char name[40];

    /* Menu open on Load State */
    serial(PCSX_SERIAL_UP, 0);
    contacts(1, 30, 180);
    assert(!strcmp(item(), "Save State") && !pcsx_serial_buttons());
    run(500);
    assert(strcmp(item(), "Save State"));
    run(40);
    strcpy(name, item());
    run(400);
    assert(!strcmp(item(), name) && !pcsx_serial_buttons());
    RELEASE();
    run(40);

    /* B closes the menu; then the game */
    press(PCSX_SERIAL_B);
    assert(!p4_menu_active() && running);
    run(40);
    serial(PCSX_SERIAL_DOWN, 0);
    contacts(1, CROSS_X, CROSS_Y);
    run(40);
    assert(game_input() == (PCSX_SERIAL_DOWN | PCSX_SERIAL_B));
    run(440);
    assert(game_input() == (PCSX_SERIAL_DOWN | PCSX_SERIAL_B));
    run(40);
    assert(game_input() == PCSX_SERIAL_B && !pcsx_serial_buttons());
    serial(PCSX_SERIAL_UP, 0);
    RELEASE();
    run(40);
    assert(game_input() == PCSX_SERIAL_UP);
    serial(0, 0);
    assert(!game_input());
}

/* One Menu press and a serial HOME are two requests; a contact held across
   the toggle is not a press. Select and Start open the menu once. */
static void check_requests(void)
{
    unsigned stopped = stops;

    contacts(1, MENU_X, MENU_Y);
    run(40);
    assert(p4_menu_active());
    serial(0, PCSX_SERIAL_COMMAND_HOME);
    assert(!p4_menu_active());
    run(200);
    assert(!p4_menu_active() && stops == stopped + 1);
    RELEASE();
    run(40);

    contacts(2, 20, 20, 780, 20);
    run(40);
    assert(p4_menu_active() && stops == stopped + 2);
    run(200);
    assert(p4_menu_active() && stops == stopped + 2);
    RELEASE();
    run(40);
}

/* Cross and Circle leave the menu; the held contact does not reach the game. */
static void check_resume(void)
{
    assert(p4_menu_active());
    contacts(1, CROSS_X, CROSS_Y);
    run(40);
    assert(!p4_menu_active() && running);
    run(200);
    assert(!game_input());
    RELEASE();
    run(40);
    contacts(1, CROSS_X, CROSS_Y);
    run(40);
    assert(game_input() == PCSX_SERIAL_B);
    RELEASE();
    run(40);

    contacts(1, MENU_X, MENU_Y);
    run(40);
    RELEASE();
    run(40);
    assert(p4_menu_active() && !strcmp(item(), "Resume"));
    contacts(1, CIRCLE_X, CIRCLE_Y);
    run(40);
    assert(!p4_menu_active() && running);
    run(100);
    assert(!game_input());
    RELEASE();
    run(40);
}

/* The items, their values, and saving changes between frames; a failed
   write is not retried, as for the other settings. */
static void check_settings(void)
{
    contacts(1, MENU_X, MENU_Y);
    run(40);
    RELEASE();
    run(40);
    press(PCSX_SERIAL_UP);
    assert(!strcmp(item(), "Settings"));
    press(PCSX_SERIAL_A);
    press(PCSX_SERIAL_UP);
    assert(!strcmp(item(), "Pad Opacity"));
    unsigned changes = pad_changes;
    press(PCSX_SERIAL_RIGHT);
    assert(p4_board_virtual_pad_opacity() == 50 && pad_changes > changes);
    press(PCSX_SERIAL_LEFT);
    press(PCSX_SERIAL_LEFT);
    assert(p4_board_virtual_pad_opacity() == 100);
    press(PCSX_SERIAL_RIGHT);
    assert(p4_board_virtual_pad_opacity() == 25);
    press(PCSX_SERIAL_RIGHT);
    press(PCSX_SERIAL_UP);
    assert(!strcmp(item(), "Virtual Pad"));
    press(PCSX_SERIAL_RIGHT);
    assert(!p4_board_virtual_pad_enabled());
    serial(0, PCSX_SERIAL_COMMAND_HOME);
    assert(!p4_menu_active());
    p4_menu_upkeep();
    assert(setting_writes == 2 && !strcmp(setting_pad, "off")
            && !strcmp(setting_opacity, "50"));
    p4_menu_upkeep();
    assert(setting_writes == 2);
    /* Hidden: no buttons; a double tap shows the pad and saves it. */
    run(40);
    contacts(1, CROSS_X, CROSS_Y);
    run(40);
    assert(!game_input());
    RELEASE();
    run(80);
    contacts(1, CROSS_X, CROSS_Y);
    run(40);
    RELEASE();
    run(40);
    assert(p4_board_virtual_pad_enabled());
    setting_fails = true;
    p4_menu_upkeep();
    p4_menu_upkeep();
    assert(setting_writes == 3 && !strcmp(setting_pad, "off"));
}

/* The first draw allocates p4_dsi_pad_bytes() (each picture rounded up to
   128 B); a failed allocation frees the pictures already made. */
static void check_pad_bytes(void)
{
    static uint16_t frame[480 * 800];

    assert(p4_dsi_pad_bytes() == 1224448);
    art_bytes = 0;
    assert(p4_dsi_pad_draw(frame, P4_VIRTUAL_PAD_VISIBLE, 25, 0, 480, 0, 800) == ESP_OK);
    assert(art_bytes == p4_dsi_pad_bytes() && art_live == 4);
    p4_dsi_pad_shutdown();
    assert(art_live == 0);
    art_bytes = 0;
    art_limit = p4_dsi_pad_bytes() - 1;
    assert(p4_dsi_pad_draw(frame, P4_VIRTUAL_PAD_VISIBLE, 25, 0, 480, 0, 800) == ESP_ERR_NO_MEM);
    assert(art_live == 0);
    art_limit = SIZE_MAX;
}

#if CONFIG_PCSX_P4_USB_PAD
/* The USB pad in the menu and the game: a Home tap between two polls, a
   quiet long hold that keeps repeating, buttons held at close kept from
   the game until released, and the pad with touch and serial buttons. */
static void check_usb_pad(void)
{
    char name[40];

    usb_open = true;
    assert(!p4_menu_active());
    usb_pad(P4_USB_PAD_HOME);
    usb_pad(0);
    run(40);
    assert(p4_menu_active() && !strcmp(item(), "Resume"));
    /* Held 2 s without other input: the menu keeps repeating. */
    usb_pad(PCSX_SERIAL_DOWN);
    run(600);
    strcpy(name, item());
    bool moved = false;
    for (unsigned t = 0; t < 1400; t += 100)
    {
        run(100);
        moved |= strcmp(item(), name) != 0;
    }
    assert(moved);
    usb_pad(0);
    run(40);
    strcpy(name, item());
    run(600);
    assert(!strcmp(item(), name));
    /* Up to Resume, then A closes the menu while held. */
    while (strcmp(item(), "Resume"))
    {
        usb_pad(PCSX_SERIAL_UP);
        run(40);
        usb_pad(0);
        run(40);
    }
    assert(game_input() == 0);
    usb_pad(PCSX_SERIAL_A);
    run(40);
    assert(!p4_menu_active() && running);
    assert(game_input() == 0);
    run(400);
    assert(game_input() == 0);
    usb_pad(PCSX_SERIAL_A | PCSX_SERIAL_X);
    assert(game_input() == PCSX_SERIAL_X);
    usb_pad(PCSX_SERIAL_X);
    assert(game_input() == PCSX_SERIAL_X);
    usb_pad(PCSX_SERIAL_A | PCSX_SERIAL_X);
    assert(game_input() == (PCSX_SERIAL_A | PCSX_SERIAL_X));
    /* With serial buttons and Home bit outside the game's bits */
    serial(PCSX_SERIAL_DOWN, 0);
    assert(game_input() == (PCSX_SERIAL_A | PCSX_SERIAL_X | PCSX_SERIAL_DOWN));
    usb_pad(PCSX_SERIAL_A | P4_USB_PAD_HOME);
    assert(game_input() == (PCSX_SERIAL_A | PCSX_SERIAL_DOWN));
    run(40);
    assert(p4_menu_active());
    usb_pad(0);
    serial(0, 0);
    run(40);
    usb_pad(P4_USB_PAD_HOME);
    run(40);
    usb_pad(0);
    run(40);
    assert(!p4_menu_active());
    usb_open = false;
}

#endif
int main(void)
{
    p4_ui_set_size(400, 240);
    p4_dsi_pad_init();
    pcsx_serial_parser_init(&parser);
    check_unavailable();
    check_init();
    check_contacts();
    check_menu_touch();
    check_repeat();
    check_serial_expiry();
    check_requests();
    check_resume();
    check_settings();
    check_pad_bytes();
#if CONFIG_PCSX_P4_USB_PAD
    check_usb_pad();
#endif
    touch_exit();
    p4_dsi_touch_shutdown();
    assert(!p4_board_virtual_pad_available() && bus_users == 0);
    puts("VIRTUAL_PAD_CONSOLE PASS: touch-only menu, repeat, serial expiry, requests, "
            "cancel at open and close, settings, unavailable panel");
    return 0;
}
