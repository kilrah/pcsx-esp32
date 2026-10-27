/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_keyboard.c and p4_wifi_ui.c with a scripted pad:
   typing, delete, pages, the function keys, OK and cancel, Home and the
   console closing the menu, the length limit, key repeat, the secret field,
   and the network list with a hidden network typed in. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4_keyboard.c"
#include "p4_wifi_ui.c"

#define PICTURE_PIXELS (320 * 240)

/* The pad: one entry per poll, then nothing held */
static uint32_t script[256];
static int script_length, script_at;
static bool home_next, quit;
static int64_t now_us = 1000000;
static uint16_t pixels[PICTURE_PIXELS], shown[PICTURE_PIXELS];
static unsigned draws;

int64_t esp_timer_get_time(void)
{
    return now_us;
}

void vTaskDelay(TickType_t ticks)
{
    now_us += (int64_t)ticks * 1000;
    if (script_at < script_length)
        script_at++;
}

uint32_t p4_menu_screen_input(void)
{
    uint32_t held = script_at < script_length ? script[script_at] : 0;

    /* Home is one press at the end of the script. */
    if (home_next && script_at == script_length)
    {
        home_next = false;
        held |= P4_MENU_INPUT_HOME;
    }
    return held;
}

bool p4_menu_screen_quit(void)
{
    return quit && script_at == script_length;
}

void p4_menu_screen_backdrop(uint16_t *pixels, const uint16_t *frame)
{
    p4_ui_backdrop(pixels, frame);
}

void p4_menu_screen_draw(const uint16_t *picture)
{
    memcpy(shown, picture, sizeof(shown));
    draws++;
}

/* Networks found by a scan */
static struct p4_wifi_ap found[3];
static size_t found_count;
static unsigned scans;

size_t p4_wifi_scan(struct p4_wifi_ap *aps, size_t max)
{
    assert(max == P4_WIFI_SCAN_MAX);
    scans++;
    memcpy(aps, found, found_count * sizeof(*aps));
    return found_count;
}

/* A press and its release */
static void add(uint32_t buttons)
{
    assert(script_length + 2 <= (int)(sizeof(script) / sizeof(script[0])));
    script[script_length++] = buttons;
    script[script_length++] = 0;
}

static void add_times(uint32_t buttons, int count)
{
    while (count--)
        add(buttons);
}

static void start(void)
{
    script_length = script_at = 0;
    home_next = quit = false;
    /* The button that opened the screen is still held, then released. */
    script[script_length++] = PCSX_SERIAL_A;
    script[script_length++] = 0;
}

/* Whether the text was drawn at x, y in the color, as p4_ui_text draws it */
static bool text_at(int x, int y, const char *text, uint16_t color)
{
    static uint16_t expect[PICTURE_PIXELS];

    memcpy(expect, shown, sizeof(expect));
    p4_ui_text(expect, x, y, text, 40, color);
    return !memcmp(expect, shown, sizeof(expect));
}

static enum p4_ui_exit run(char *text, size_t size, bool secret)
{
    return p4_keyboard_run(pixels, NULL, "Title", text, size, secret);
}

static void test_typing(void)
{
    char text[65] = "x\001y";

    /* The cursor starts on 'q'. Unprintable text is left out. */
    start();
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_B);
    add(PCSX_SERIAL_RIGHT);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_R);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_R);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_L);
    add(PCSX_SERIAL_L);
    add(PCSX_SERIAL_START);
    assert(run(text, sizeof(text), false) == P4_UI_DONE);
    assert(!strcmp(text, "xywW_"));
    assert(text_at(KEYBOARD_TEXT_X, KEYBOARD_TITLE_Y, "Title", P4_UI_COLOR_TITLE));
    assert(text_at(KEYBOARD_TEXT_X, KEYBOARD_HELP_Y, "Select: Cancel", P4_UI_COLOR_DIM));

    /* Select cancels and keeps the text. */
    start();
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_SELECT);
    assert(run(text, sizeof(text), false) == P4_UI_BACK && !strcmp(text, "xywW_"));
    /* Home and the console leave without a change. */
    start();
    add(PCSX_SERIAL_A);
    home_next = true;
    assert(run(text, sizeof(text), false) == P4_UI_RESUME && !strcmp(text, "xywW_"));
    start();
    add(PCSX_SERIAL_A);
    quit = true;
    assert(run(text, sizeof(text), false) == P4_UI_QUIT && !strcmp(text, "xywW_"));
    /* The held A from the menu types nothing. */
    start();
    add(PCSX_SERIAL_START);
    text[0] = '\0';
    assert(run(text, sizeof(text), false) == P4_UI_DONE && !text[0]);
}

static void test_function_keys(void)
{
    char text[65] = "";

    /* Down three rows to Shift, then a whole key at a time: Shift, Sym,
       Space, Del, OK. Shift makes 'q' a 'Q' after moving back up. */
    start();
    add_times(PCSX_SERIAL_DOWN, 3);
    add(PCSX_SERIAL_A);
    add_times(PCSX_SERIAL_DOWN, 2);
    add(PCSX_SERIAL_A);
    add_times(PCSX_SERIAL_UP, 2);
    add(PCSX_SERIAL_RIGHT);
    add(PCSX_SERIAL_RIGHT);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_RIGHT);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_RIGHT);
    add(PCSX_SERIAL_A);
    assert(run(text, sizeof(text), false) == P4_UI_DONE);
    assert(!strcmp(text, "Q "));

    /* Sym: the symbols page. Up from Sym passes the empty cell above it;
       Right on the last row passes its empty cells. */
    start();
    add_times(PCSX_SERIAL_DOWN, 3);
    add(PCSX_SERIAL_RIGHT);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_UP);
    add(PCSX_SERIAL_A);
    add_times(PCSX_SERIAL_RIGHT, 2);
    add(PCSX_SERIAL_A);
    add_times(PCSX_SERIAL_LEFT, 4);
    add(PCSX_SERIAL_DOWN);
    add_times(PCSX_SERIAL_RIGHT, 2);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_START);
    text[0] = '\0';
    assert(run(text, sizeof(text), false) == P4_UI_DONE);
    assert(!strcmp(text, "',`"));
}

static void test_limit_and_repeat(void)
{
    char text[4] = "";

    /* At most size - 1 characters */
    start();
    add_times(PCSX_SERIAL_A, 5);
    add(PCSX_SERIAL_START);
    assert(run(text, sizeof(text), false) == P4_UI_DONE && !strcmp(text, "qqq"));

    /* Held Right: one step, the first repeat after 300 ms, then every 80 ms */
    char longer[65] = "";
    start();
    for (int i = 0; i < 20; i++)
        script[script_length++] = PCSX_SERIAL_RIGHT;
    script[script_length++] = 0;
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_START);
    assert(run(longer, sizeof(longer), false) == P4_UI_DONE && !strcmp(longer, "e"));
    start();
    for (int i = 0; i < 25; i++)
        script[script_length++] = PCSX_SERIAL_RIGHT;
    script[script_length++] = 0;
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_START);
    longer[0] = '\0';
    assert(run(longer, sizeof(longer), false) == P4_UI_DONE && !strcmp(longer, "r"));
}

static void test_secret(void)
{
    char text[65] = "ab";

    /* Stars until X; X again hides it. */
    start();
    add(PCSX_SERIAL_SELECT);
    assert(run(text, sizeof(text), true) == P4_UI_BACK);
    assert(text_at(KEYBOARD_TEXT_X + 2, KEYBOARD_FIELD_Y, "**_", P4_UI_COLOR_TITLE));
    assert(text_at(KEYBOARD_TEXT_X, KEYBOARD_HELP_Y, "Select: Cancel  X: Show",
            P4_UI_COLOR_DIM));
    start();
    add(PCSX_SERIAL_X);
    add(PCSX_SERIAL_SELECT);
    assert(run(text, sizeof(text), true) == P4_UI_BACK);
    assert(text_at(KEYBOARD_TEXT_X + 2, KEYBOARD_FIELD_Y, "ab_", P4_UI_COLOR_TITLE));
    /* Long text shows its end. */
    char long_text[65];
    memset(long_text, 'k', 50);
    long_text[50] = '\0';
    start();
    add(PCSX_SERIAL_SELECT);
    assert(run(long_text, sizeof(long_text), false) == P4_UI_BACK);
    char end[KEYBOARD_FIELD_CHARS + 1];
    memset(end, 'k', KEYBOARD_FIELD_CHARS - 1);
    end[KEYBOARD_FIELD_CHARS - 1] = '_';
    end[KEYBOARD_FIELD_CHARS] = '\0';
    assert(text_at(KEYBOARD_TEXT_X + 2, KEYBOARD_FIELD_Y, end, P4_UI_COLOR_TITLE));
}

static void test_network_list(void)
{
    char ssid[33] = "";

    found_count = 3;
    snprintf(found[0].ssid, sizeof(found[0].ssid), "Home");
    found[0].rssi = -40;
    found[0].secure = true;
    snprintf(found[1].ssid, sizeof(found[1].ssid), "Cafe");
    found[1].rssi = -71;
    snprintf(found[2].ssid, sizeof(found[2].ssid), "Office");
    found[2].rssi = -80;
    found[2].secure = true;

    /* Down to the second network and choose it */
    start();
    add(PCSX_SERIAL_DOWN);
    add(PCSX_SERIAL_A);
    assert(p4_wifi_ui_choose(pixels, NULL, ssid, sizeof(ssid)) == P4_UI_DONE);
    assert(!strcmp(ssid, "Cafe") && scans == 1);
    assert(text_at(WIFI_TEXT_X, WIFI_TITLE_Y, "Wi-Fi Networks", P4_UI_COLOR_TITLE));
    assert(text_at(WIFI_RIGHT - 9 * P4_FONT_WIDTH, WIFI_LIST_Y, " -40 Lock", P4_UI_COLOR_DIM));
    assert(text_at(WIFI_RIGHT - 9 * P4_FONT_WIDTH, WIFI_LIST_Y + P4_UI_LINE, " -71 Open",
            P4_UI_COLOR_DIM));
    assert(text_at(WIFI_TEXT_X, WIFI_LIST_Y + 3 * P4_UI_LINE, "Other network...",
            P4_UI_COLOR_DIM));

    /* Y scans again; Up wraps to "Other network...", which types a name. */
    start();
    add(PCSX_SERIAL_Y);
    add(PCSX_SERIAL_UP);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_START);
    assert(p4_wifi_ui_choose(pixels, NULL, ssid, sizeof(ssid)) == P4_UI_DONE);
    assert(!strcmp(ssid, "q") && scans == 3);

    /* An empty name or a cancel returns to the list; B leaves it. */
    start();
    found_count = 0;
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_START);
    add(PCSX_SERIAL_A);
    add(PCSX_SERIAL_SELECT);
    add(PCSX_SERIAL_B);
    assert(p4_wifi_ui_choose(pixels, NULL, ssid, sizeof(ssid)) == P4_UI_BACK);
    assert(!strcmp(ssid, "q"));
    assert(text_at(WIFI_TEXT_X, WIFI_TITLE_Y, "Wi-Fi Networks: none found",
            P4_UI_COLOR_TITLE));
    /* Home in the keyboard leaves the list too. */
    start();
    add(PCSX_SERIAL_A);
    home_next = true;
    assert(p4_wifi_ui_choose(pixels, NULL, ssid, sizeof(ssid)) == P4_UI_RESUME);
    start();
    quit = true;
    assert(p4_wifi_ui_choose(pixels, NULL, ssid, sizeof(ssid)) == P4_UI_QUIT);
}

int main(void)
{
    test_typing();
    test_function_keys();
    test_limit_and_repeat();
    test_secret();
    test_network_list();
    assert(draws);
    printf("PASS\n");
    return 0;
}
