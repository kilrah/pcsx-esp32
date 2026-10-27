/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Wi-Fi network list for the menu. */

#include "p4_wifi_ui.h"

#include "sdkconfig.h"

#if CONFIG_PCSX_P4_WIFI

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_attr.h"
#include "esp_timer.h"

#include "p4_keyboard.h"
#include "p4_menu.h"
#include "p4_ui.h"
#include "p4_wifi.h"
#include "pcsx_serial_protocol.h"

#define WIFI_POLL_MS 16
#define WIFI_REPEAT_DELAY_US 300000
#define WIFI_REPEAT_US 80000

#define WIFI_TEXT_X (P4_UI_PANEL_X + 10)
#define WIFI_RIGHT (P4_UI_PANEL_X + P4_UI_PANEL_W - 10)
#define WIFI_TITLE_Y (P4_UI_PANEL_Y + 8)
#define WIFI_LIST_Y (WIFI_TITLE_Y + P4_UI_LINE + 8)
#define WIFI_FOOTER_Y \
    (P4_UI_PANEL_Y + P4_UI_PANEL_H - 8 - P4_FONT_HEIGHT)
#define WIFI_ROWS ((WIFI_FOOTER_Y - 4 - WIFI_LIST_Y) / P4_UI_LINE)
/* Signal and lock take the right of each row. */
#define WIFI_INFO_CHARS 9
#define WIFI_NAME_WIDTH \
    (WIFI_RIGHT - WIFI_TEXT_X - (WIFI_INFO_CHARS + 1) * P4_FONT_WIDTH)

#define WIFI_BUTTON(id) PCSX_SERIAL_##id

struct wifi_list
{
    uint16_t *pixels;
    const uint16_t *frame;
    struct p4_wifi_ap aps[P4_WIFI_SCAN_MAX];
    /* Rows: the networks found, then one to type a hidden name. */
    int count;
    int cursor;
    int top;
    struct p4_ui_marquee marquee;
};

static void wifi_draw_frame(struct wifi_list *list, const char *title)
{
    p4_menu_screen_backdrop(list->pixels, list->frame);
    p4_ui_panel(list->pixels);
    p4_ui_text(list->pixels, WIFI_TEXT_X, WIFI_TITLE_Y, title, 37,
            P4_UI_COLOR_TITLE);
}

static void wifi_show_message(struct wifi_list *list, const char *message)
{
    wifi_draw_frame(list, "Wi-Fi Networks");
    p4_ui_text(list->pixels, WIFI_TEXT_X, WIFI_LIST_Y, message, 37,
            P4_UI_COLOR_TEXT);
    p4_menu_screen_draw(list->pixels);
}

static const char *wifi_row_name(struct wifi_list *list, int row)
{
    return row < list->count ? list->aps[row].ssid : "Other network...";
}

/* Draws the list and sends the picture. */
static void wifi_draw(struct wifi_list *list)
{
    uint16_t *pixels = list->pixels;
    int rows = list->count + 1;
    int y = WIFI_LIST_Y;

    wifi_draw_frame(list, list->count ? "Wi-Fi Networks" :
            "Wi-Fi Networks: none found");
    for (int i = list->top; i < rows && i < list->top + WIFI_ROWS;
            i++, y += P4_UI_LINE)
    {
        if (i == list->cursor)
            p4_ui_tint(pixels, P4_UI_PANEL_X + 4, y - 2,
                    P4_UI_PANEL_W - 8, P4_UI_LINE, P4_UI_COLOR_CURSOR);
        p4_ui_text_clip(pixels, WIFI_TEXT_X, y, wifi_row_name(list, i),
                i == list->cursor ? list->marquee.offset : 0, WIFI_NAME_WIDTH,
                i < list->count ? P4_UI_COLOR_TEXT : P4_UI_COLOR_DIM);
        if (i < list->count)
        {
            char info[WIFI_INFO_CHARS + 1];

            snprintf(info, sizeof(info), "%4d %s", list->aps[i].rssi,
                    list->aps[i].secure ? "Lock" : "Open");
            p4_ui_text(pixels, WIFI_RIGHT -
                    (int)strlen(info) * P4_FONT_WIDTH, y, info,
                    WIFI_INFO_CHARS, P4_UI_COLOR_DIM);
        }
    }
    p4_ui_text(pixels, WIFI_TEXT_X, WIFI_FOOTER_Y,
            "A: Choose  B: Back  Y: Scan again", 37, P4_UI_COLOR_DIM);
    p4_menu_screen_draw(pixels);
}

static void wifi_scan(struct wifi_list *list)
{
    wifi_show_message(list, "Scanning...");
    list->count = (int)p4_wifi_scan(list->aps,
            P4_WIFI_SCAN_MAX);
    list->cursor = 0;
    list->top = 0;
    p4_ui_marquee_reset(&list->marquee, esp_timer_get_time());
    wifi_draw(list);
}

static void wifi_move(struct wifi_list *list, uint32_t buttons)
{
    int rows = list->count + 1;

    if (buttons & WIFI_BUTTON(UP))
        list->cursor = (list->cursor + rows - 1) % rows;
    else if (buttons & WIFI_BUTTON(DOWN))
        list->cursor = (list->cursor + 1) % rows;
    else
        return;
    if (list->cursor < list->top)
        list->top = list->cursor;
    if (list->cursor >= list->top + WIFI_ROWS)
        list->top = list->cursor - WIFI_ROWS + 1;
    p4_ui_marquee_reset(&list->marquee, esp_timer_get_time());
    wifi_draw(list);
}

/* Scrolls a long cursor name. */
static void wifi_scroll(struct wifi_list *list, int64_t now_us)
{
    if (p4_ui_marquee_step(&list->marquee,
            p4_ui_text_width(wifi_row_name(list, list->cursor)),
            WIFI_NAME_WIDTH, now_us))
        wifi_draw(list);
}

enum p4_ui_exit p4_wifi_ui_choose(uint16_t *pixels,
        const uint16_t *frame, char *ssid, size_t size)
{
    /* Internal RAM is short: the list lives in PSRAM. */
    static EXT_RAM_BSS_ATTR struct wifi_list list;
    uint32_t held;
    uint32_t repeat_buttons = 0;
    int64_t repeat_us = 0;
    enum p4_ui_exit exit = P4_UI_BACK;

    list.pixels = pixels;
    list.frame = frame;
    wifi_scan(&list);

    held = p4_menu_screen_input();
    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(WIFI_POLL_MS));
        uint32_t input = p4_menu_screen_input();
        uint32_t pressed = input & ~held;
        int64_t now_us = esp_timer_get_time();

        held = input;
        if (p4_menu_screen_quit())
        {
            exit = P4_UI_QUIT;
            break;
        }
        if (pressed & P4_MENU_INPUT_HOME)
        {
            exit = P4_UI_RESUME;
            break;
        }
        if (pressed & WIFI_BUTTON(B))
            break;
        if (pressed & WIFI_BUTTON(Y))
        {
            wifi_scan(&list);
            held = p4_menu_screen_input();
            continue;
        }
        if (pressed & WIFI_BUTTON(A))
        {
            if (list.cursor < list.count)
            {
                snprintf(ssid, size, "%s", list.aps[list.cursor].ssid);
                exit = P4_UI_DONE;
                break;
            }
            char name[33] = "";

            exit = p4_keyboard_run(pixels, frame, "Network name", name,
                    sizeof(name), false);
            if (exit == P4_UI_DONE && name[0])
            {
                snprintf(ssid, size, "%s", name);
                break;
            }
            /* Home and quit leave the list too; a cancel returns to it. */
            if (exit == P4_UI_RESUME || exit == P4_UI_QUIT)
                break;
            exit = P4_UI_BACK;
            wifi_draw(&list);
            held = p4_menu_screen_input();
            continue;
        }
        repeat_buttons &= input;
        if (pressed & (WIFI_BUTTON(UP) | WIFI_BUTTON(DOWN)))
        {
            repeat_buttons = pressed & (WIFI_BUTTON(UP) | WIFI_BUTTON(DOWN));
            wifi_move(&list, repeat_buttons);
            repeat_us = now_us + WIFI_REPEAT_DELAY_US;
        }
        else if (repeat_buttons && now_us >= repeat_us)
        {
            wifi_move(&list, repeat_buttons);
            repeat_us = now_us + WIFI_REPEAT_US;
        }
        else
            wifi_scroll(&list, now_us);
    }
    return exit;
}

#endif
