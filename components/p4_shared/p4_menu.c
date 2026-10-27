/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_menu.h"
#include "p4_board.h"
#include "p4_settings.h"
#include "p4_osd.h"
#include "p4_ui.h"
#include "pcsx_board.h"
#include "pcsx_control.h"
#include "pcsx_memcard.h"
#include "pcsx_profile.h"
#include "pcsx_serial.h"
#include "pcsx_serial_protocol.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

/* The 480-line mode until a choice is saved, from the panel rows */
static enum pcsx_interlace interlace_default(void)
{
    unsigned width, height;

    pcsx_board_panel(&width, &height);
    return pcsx_interlace_default(height);
}

#if CONFIG_PCSX_P4_MENU

#define MENU_TITLE "PCSX ReARMed (RV32 JIT by MK)"
#define MENU_BYTES ((size_t)p4_ui_width() * p4_ui_height() * 2)
#define MENU_REPEAT_DELAY_US 300000
#define MENU_REPEAT_US 80000
#define MENU_TEXT_X (P4_UI_PANEL_X + 10)
#define MENU_TEXT_CHARS ((P4_UI_PANEL_W - 20) / P4_FONT_WIDTH)
#define MENU_TITLE_Y (P4_UI_PANEL_Y + 8)
#define MENU_LIST_Y (MENU_TITLE_Y + 2 * P4_UI_LINE + 8)
#define MENU_GAMES_Y (MENU_TITLE_Y + P4_UI_LINE + 8)
/* Values end here on the main page; the slot box sits right of the list. */
#define MENU_LIST_RIGHT (P4_UI_PANEL_X + 140)
#define MENU_WIDE_RIGHT (P4_UI_PANEL_X + P4_UI_PANEL_W - 10)
#define MENU_BOX_X (P4_UI_PANEL_X + 150)
#define MENU_BOX_W 120
#define MENU_BOX_H 80
#define MENU_BOX_CHARS (MENU_BOX_W / P4_FONT_WIDTH)
#define MENU_NAME_LINES 4
#define MENU_FOOTER_Y (P4_UI_PANEL_Y + P4_UI_PANEL_H - 8 - P4_FONT_HEIGHT)
#define MENU_ROWS(y) ((MENU_FOOTER_Y - 4 - (y)) / P4_UI_LINE)
#define MENU_DIRECTIONS (PCSX_SERIAL_UP | PCSX_SERIAL_DOWN | PCSX_SERIAL_LEFT | PCSX_SERIAL_RIGHT)
#define MENU_OPEN_KEYS (PCSX_SERIAL_SELECT | PCSX_SERIAL_START)
#define MENU_GAMES 128
#define MENU_SLOTS 10
#define FRAMESKIP_MAX 9
#define THRESHOLD_MIN 10
#define THRESHOLD_MAX 90
#define THRESHOLD_STEP 10
#define THRESHOLD_DEFAULT 50

enum page
{
    PAGE_MAIN,
    PAGE_SETTINGS,
    PAGE_GAMES,
};

enum item
{
    ITEM_RESUME,
    ITEM_SLOT,
    ITEM_SAVE,
    ITEM_LOAD,
    ITEM_RESET,
    ITEM_GAME_LIST,
    ITEM_SETTINGS,
    ITEM_FRAMESKIP,
    ITEM_THRESHOLD,
    ITEM_VOLUME,
    ITEM_MUTE,
    ITEM_STALLS,
    ITEM_INTERLACE,
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    ITEM_VIRTUAL_PAD,
    ITEM_PAD_OPACITY,
#endif
    ITEMS
};

enum pending
{
    PENDING_NONE,
    PENDING_SAVE,
    PENDING_LOAD
};

static const char *TAG = "p4_nano";
static const char *const page_names[] = {"Main", "Settings", "Game List"};
static const char *const item_names[ITEMS] = {
    "Resume", "Slot", "Save State", "Load State", "Reset Game", "Game List", "Settings",
    "Frameskip", "Threshold", "Volume", "Mute", "CPU Stalls", "Interlace",
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    "Virtual Pad", "Pad Opacity",
#endif
};
static const enum page item_pages[ITEMS] = {
    [ITEM_FRAMESKIP] = PAGE_SETTINGS,
    [ITEM_THRESHOLD] = PAGE_SETTINGS,
    [ITEM_VOLUME] = PAGE_SETTINGS,
    [ITEM_MUTE] = PAGE_SETTINGS,
    [ITEM_STALLS] = PAGE_SETTINGS,
    [ITEM_INTERLACE] = PAGE_SETTINGS,
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    [ITEM_VIRTUAL_PAD] = PAGE_SETTINGS,
    [ITEM_PAD_OPACITY] = PAGE_SETTINGS,
#endif
};
/* The frameskip, changed by the console task and read by the frontend task:
   0 off, PCSX_BOARD_FRAMESKIP_AUTO, or frames skipped after each drawn one */
static atomic_int frameskip_frames;
static atomic_uint frameskip_threshold = THRESHOLD_DEFAULT;
static atomic_uint frameskip_changes;
/* As in the settings file; frontend task only */
static int frames_saved;
static unsigned threshold_saved = THRESHOLD_DEFAULT;
/* CPU and GTE stall emulation, changed by the console task and read by the
   frontend task; on at first */
static atomic_bool stalls_on = true;
/* As in the settings file; frontend task only */
static bool stalls_saved = true;
/* The 480-line mode, changed by the console task and read by any task */
static atomic_int interlace_mode = -1;
/* As in the settings file; frontend task only */
static int interlace_saved = -1;
static const char *const interlace_keys[PCSX_INTERLACE_MODES] = {
    "progressive", "discard", "bob", "weave",
};
static const char *const interlace_names[PCSX_INTERLACE_MODES] = {
    "Progressive", "Discard", "Bob", "Weave",
};
#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* As in the settings file; frontend task only */
static bool pad_saved;
static unsigned pad_opacity_saved = 25;
/* Set while the menu is open: the game gets no touch buttons. Any task
   reads it. */
static atomic_bool touch_blocked;
#endif

/* The console task owns all of it. */
static struct
{
    bool open, was_running;
    enum page page;
    /* The pages under this one, for Back */
    struct
    {
        enum page page;
        int cursor, top;
    } stack[2];
    int depth;
    enum item items[ITEMS];
    int rows, cursor, top;
    unsigned slot;
    /* The size of the selected slot's file, or -1 */
    long slot_size;
    enum pending pending;
    uint32_t ticket;
    unsigned request_slot;
    char message[40];
    /* Buttons of the last message, the ones repeating and when */
    uint16_t held;
    uint16_t repeat;
    int64_t repeat_us, input_us;
    /* The game name on the main page; the cursor name in the game list */
    char name[P4_GAME_NAME];
    struct p4_ui_marquee marquee;
    char (*games)[P4_GAME_NAME];
    int game_count, game_current;
    uint16_t *picture, *saved;
} menu;
/* Buttons held while closed, for Select and Start */
static uint16_t closed_held;

static bool speaker(void)
{
    int db;

    return p4_audio_volume(0, &db);
}

static int list_y(void)
{
    return menu.page == PAGE_GAMES ? MENU_GAMES_Y : MENU_LIST_Y;
}

static bool item_shown(enum item item)
{
    if (item_pages[item] != menu.page)
        return false;
    if (item == ITEM_GAME_LIST)
        return menu.game_count > 0;
    if (item == ITEM_THRESHOLD)
        return atomic_load(&frameskip_frames) == PCSX_BOARD_FRAMESKIP_AUTO;
    if (item == ITEM_VOLUME || item == ITEM_MUTE)
        return speaker();
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    if (item == ITEM_VIRTUAL_PAD || item == ITEM_PAD_OPACITY)
        return p4_board_virtual_pad_available();
#endif
    return true;
}

static void build_rows(void)
{
    menu.rows = 0;
    if (menu.page == PAGE_GAMES)
        menu.rows = menu.game_count;
    else
        for (int i = 0; i < ITEMS; i++)
            if (item_shown((enum item)i))
                menu.items[menu.rows++] = (enum item)i;
    if (menu.cursor >= menu.rows)
        menu.cursor = menu.rows ? menu.rows - 1 : 0;
}

/* The CUE file name without its extension */
static void game_name(void)
{
    const char *path = p4_game_path();
    const char *base = strrchr(path, '/');

    base = base ? base + 1 : path;
    const char *dot = strrchr(base, '.');
    int length = dot && dot != base ? (int)(dot - base) : (int)strlen(base);
    snprintf(menu.name, sizeof(menu.name), "%.*s", length, base);
    if (!menu.name[0])
        snprintf(menu.name, sizeof(menu.name), "No game loaded");
}

/* The folder of this boot's game, as a game list index, or -1 */
static int current_game(void)
{
    const char *prefix = "/sdcard/roms/";
    const char *path = p4_game_path();

    if (strncmp(path, prefix, strlen(prefix)))
        return -1;
    path += strlen(prefix);
    const char *slash = strchr(path, '/');
    for (int i = 0; slash && i < menu.game_count; i++)
        if (strlen(menu.games[i]) == (size_t)(slash - path)
                && !strncmp(menu.games[i], path, slash - path))
            return i;
    return -1;
}

static bool item_value(enum item item, char *value, size_t size)
{
    int frames = atomic_load(&frameskip_frames), db;
    bool muted;

    if (item == ITEM_SLOT)
        snprintf(value, size, "< %u >", menu.slot);
    else if (item == ITEM_FRAMESKIP && frames == PCSX_BOARD_FRAMESKIP_AUTO)
        snprintf(value, size, "< Auto >");
    else if (item == ITEM_FRAMESKIP && frames)
        snprintf(value, size, "< %d >", frames);
    else if (item == ITEM_FRAMESKIP)
        snprintf(value, size, "< Off >");
    else if (item == ITEM_THRESHOLD)
        snprintf(value, size, "< %u%% >", atomic_load(&frameskip_threshold));
    else if (item == ITEM_VOLUME && p4_audio_volume(0, &db))
        snprintf(value, size, "< %d dB >", db);
    else if (item == ITEM_MUTE && p4_audio_mute(-1, &muted))
        snprintf(value, size, "< %s >", muted ? "On" : "Off");
    else if (item == ITEM_STALLS)
        snprintf(value, size, "< %s >", atomic_load(&stalls_on) ? "On" : "Off");
    else if (item == ITEM_INTERLACE)
        snprintf(value, size, "< %s >", interlace_names[pcsx_board_interlace()]);
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    else if (item == ITEM_VIRTUAL_PAD)
        snprintf(value, size, p4_board_virtual_pad_enabled() ? "< On >" : "< Off >");
    else if (item == ITEM_PAD_OPACITY)
        snprintf(value, size, "< %u%% >", p4_board_virtual_pad_opacity());
#endif
    else if (item == ITEM_GAME_LIST || item == ITEM_SETTINGS)
        snprintf(value, size, ">");
    else
        return false;
    return true;
}

/* The slot box: whether the slot holds a state, and its size */
static void draw_slot(uint16_t *pixels)
{
    const int y0 = MENU_LIST_Y - 2;
    char text[24];

    p4_ui_fill(pixels, MENU_BOX_X, y0, MENU_BOX_W, MENU_BOX_H, P4_UI_COLOR_EMPTY);
    if (menu.slot_size < 0)
        snprintf(text, sizeof(text), "Empty");
    else
        snprintf(text, sizeof(text), "Saved");
    int x = MENU_BOX_X + (MENU_BOX_W - p4_ui_text_width(text)) / 2;
    int y = y0 + (MENU_BOX_H - P4_FONT_HEIGHT) / 2;
    if (menu.slot_size >= 0)
        y -= P4_UI_LINE / 2;
    p4_ui_text(pixels, x, y, text, MENU_BOX_CHARS, P4_UI_COLOR_DIM);
    if (menu.slot_size >= 0)
    {
        snprintf(text, sizeof(text), "%ld KiB", (menu.slot_size + 1023) / 1024);
        x = MENU_BOX_X + (MENU_BOX_W - p4_ui_text_width(text)) / 2;
        p4_ui_text(pixels, x, y + P4_UI_LINE, text, MENU_BOX_CHARS,
                P4_UI_COLOR_DIM);
    }
    p4_ui_frame(pixels, MENU_BOX_X - 1, y0 - 1, MENU_BOX_W + 2, MENU_BOX_H + 2,
            P4_UI_COLOR_BORDER);
    snprintf(text, sizeof(text), "Slot %u", menu.slot);
    p4_ui_text(pixels, MENU_BOX_X, y0 + MENU_BOX_H + 4, text, MENU_BOX_CHARS,
            P4_UI_COLOR_DIM);
}

/* Right of the list, a box in place of a picture, and the cursor's whole
   name under it, wrapped at spaces */
static void draw_game_name(uint16_t *pixels)
{
    const int y0 = MENU_GAMES_Y - 2;
    const char *text = "No picture", *rest = menu.games[menu.cursor];

    p4_ui_fill(pixels, MENU_BOX_X, y0, MENU_BOX_W, MENU_BOX_H, P4_UI_COLOR_EMPTY);
    p4_ui_text(pixels, MENU_BOX_X + (MENU_BOX_W - p4_ui_text_width(text)) / 2,
            y0 + (MENU_BOX_H - P4_FONT_HEIGHT) / 2, text, MENU_BOX_CHARS,
            P4_UI_COLOR_DIM);
    p4_ui_frame(pixels, MENU_BOX_X - 1, y0 - 1, MENU_BOX_W + 2, MENU_BOX_H + 2,
            P4_UI_COLOR_BORDER);
    for (int line = 0; line < MENU_NAME_LINES && *rest; line++)
    {
        char part[MENU_BOX_CHARS + 1];
        int y = y0 + MENU_BOX_H + 4 + line * P4_UI_LINE;
        size_t take = strlen(rest);

        /* The last line takes the rest and ends in "..." if cut. */
        if (line == MENU_NAME_LINES - 1 || take <= MENU_BOX_CHARS)
        {
            p4_ui_text(pixels, MENU_BOX_X, y, rest, MENU_BOX_CHARS, P4_UI_COLOR_TEXT);
            break;
        }
        take = MENU_BOX_CHARS;
        for (size_t i = MENU_BOX_CHARS; i > 0; i--)
            if (rest[i] == ' ')
            {
                take = i;
                break;
            }
        memcpy(part, rest, take);
        part[take] = '\0';
        p4_ui_text(pixels, MENU_BOX_X, y, part, MENU_BOX_CHARS, P4_UI_COLOR_TEXT);
        rest += take;
        while (*rest == ' ')
            rest++;
    }
}

static void compose(uint16_t *pixels)
{
    const bool games = menu.page == PAGE_GAMES;
    const int right = menu.page == PAGE_SETTINGS ? MENU_WIDE_RIGHT : MENU_LIST_RIGHT;
    const int y0 = list_y(), rows = MENU_ROWS(y0);
    char text[48];
    int y = MENU_TITLE_Y;

    memcpy(pixels, menu.saved, MENU_BYTES);
    p4_ui_dim(pixels);
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    /* The board shows the touch pad between the dimmed screen and the menu. */
    uint16_t *background;
    uint32_t *layer = p4_lcd_menu_layer(&background);
    if (layer)
    {
        memcpy(background, pixels, MENU_BYTES);
        memset(layer, 0, MENU_BYTES * 2);
    }
    p4_ui_set_layer(pixels, layer);
#endif
    p4_ui_panel(pixels);
    if (games)
        snprintf(text, sizeof(text), "Game List (%d)", menu.game_count);
    p4_ui_text(pixels, MENU_TEXT_X, y, games ? text : MENU_TITLE, MENU_TEXT_CHARS,
            P4_UI_COLOR_TITLE);
    y += P4_UI_LINE;
    if (menu.page == PAGE_MAIN)
        p4_ui_text_clip(pixels, MENU_TEXT_X, y, menu.name, menu.marquee.offset,
                P4_UI_PANEL_W - 20, P4_UI_COLOR_DIM);
    else if (!games)
        p4_ui_text(pixels, MENU_TEXT_X, y, page_names[menu.page], MENU_TEXT_CHARS,
                P4_UI_COLOR_DIM);

    y = y0;
    for (int i = menu.top; i < menu.rows && i < menu.top + rows; i++, y += P4_UI_LINE)
    {
        if (i == menu.cursor)
            p4_ui_tint(pixels, P4_UI_PANEL_X + 4, y - 2,
                    right + 4 - P4_UI_PANEL_X - 4, P4_UI_LINE,
                    P4_UI_COLOR_CURSOR);
        if (games)
        {
            /* The game of this boot is marked. */
            int x = MENU_TEXT_X;
            if (i == menu.game_current)
            {
                p4_ui_text(pixels, x, y, "*", 1, P4_UI_COLOR_TITLE);
                x += 2 * P4_FONT_WIDTH;
            }
            p4_ui_text_clip(pixels, x, y, menu.games[i],
                    i == menu.cursor ? menu.marquee.offset : 0, right - x,
                    P4_UI_COLOR_TEXT);
            continue;
        }
        p4_ui_text(pixels, MENU_TEXT_X, y, item_names[menu.items[i]], MENU_TEXT_CHARS,
                P4_UI_COLOR_TEXT);
        if (item_value(menu.items[i], text, sizeof(text)))
            p4_ui_text(pixels, right - p4_ui_text_width(text), y, text,
                    MENU_TEXT_CHARS, P4_UI_COLOR_TEXT);
    }
    if (games && !menu.rows)
        p4_ui_text(pixels, MENU_TEXT_X, y0, "No games on the card", MENU_TEXT_CHARS,
                P4_UI_COLOR_DIM);
    /* Marks for more rows above or below, right of the list */
    if (menu.top)
        p4_ui_text(pixels, right + 1, y0, "^", 1, P4_UI_COLOR_DIM);
    if (menu.top + rows < menu.rows)
        p4_ui_text(pixels, right + 1, y0 + (rows - 1) * P4_UI_LINE, "v", 1,
                P4_UI_COLOR_DIM);
    if (menu.page == PAGE_MAIN)
        draw_slot(pixels);
    else if (games && menu.rows)
        draw_game_name(pixels);
    /* A message takes the place of the button help. */
    if (menu.message[0])
        p4_ui_text(pixels, MENU_TEXT_X, MENU_FOOTER_Y, menu.message, MENU_TEXT_CHARS,
                P4_UI_COLOR_TITLE);
    else
        p4_ui_text(pixels, MENU_TEXT_X, MENU_FOOTER_Y,
                games ? "A: Play  B: Back" : "A: OK  B: Back  Left/Right: Change",
                MENU_TEXT_CHARS, P4_UI_COLOR_DIM);
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    p4_ui_set_layer(NULL, NULL);
#endif
}

static void redraw(void)
{
    compose(menu.picture);
    esp_err_t result = p4_lcd_menu_present(menu.picture);
    if (result != ESP_OK)
        ESP_LOGW(TAG, "Menu draw failed: %s", esp_err_to_name(result));
}

static void show(const char *message)
{
    snprintf(menu.message, sizeof(menu.message), "%s", message);
    redraw();
}

static void read_slot(void)
{
    menu.slot_size = p4_state_size(menu.slot);
}

/* The marquee follows the main page's game name or the list's cursor name. */
static void reset_marquee(void)
{
    p4_ui_marquee_reset(&menu.marquee, esp_timer_get_time());
}

static void open_page(enum page page)
{
    menu.stack[menu.depth].page = menu.page;
    menu.stack[menu.depth].cursor = menu.cursor;
    menu.stack[menu.depth].top = menu.top;
    menu.depth++;
    menu.page = page;
    menu.cursor = menu.top = 0;
    menu.message[0] = '\0';
    build_rows();
    if (page == PAGE_GAMES && menu.game_current >= 0)
    {
        /* The cursor starts on this boot's game. */
        int rows = MENU_ROWS(MENU_GAMES_Y);
        menu.cursor = menu.game_current;
        if (menu.cursor >= rows)
            menu.top = menu.cursor - rows / 2;
        if (menu.rows > rows && menu.top > menu.rows - rows)
            menu.top = menu.rows - rows;
    }
    reset_marquee();
    redraw();
}

/* False on the main page: Back then closes the menu. */
static bool close_page(void)
{
    if (!menu.depth)
        return false;
    menu.depth--;
    menu.page = menu.stack[menu.depth].page;
    menu.cursor = menu.stack[menu.depth].cursor;
    menu.top = menu.stack[menu.depth].top;
    menu.message[0] = '\0';
    build_rows();
    reset_marquee();
    redraw();
    return true;
}

static void close_menu(bool restore)
{
    menu.open = false;
    menu.pending = PENDING_NONE;
    p4_lcd_menu_close(menu.saved);
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    /* Contacts held now do not reach the resumed game. */
    p4_board_virtual_pad_cancel();
    atomic_store(&touch_blocked, false);
#endif
    if (restore)
        pcsx_control_set_running(menu.was_running);
}

static void resume(void)
{
    close_menu(false);
    pcsx_control_set_running(true);
}

static void move_cursor(int to)
{
    int rows = MENU_ROWS(list_y());

    menu.cursor = to;
    if (menu.cursor < menu.top)
        menu.top = menu.cursor;
    if (menu.cursor >= menu.top + rows)
        menu.top = menu.cursor - rows + 1;
    if (menu.page == PAGE_GAMES)
        reset_marquee();
}

static void set_frameskip(int frames, unsigned threshold)
{
    atomic_store(&frameskip_frames, frames);
    atomic_store(&frameskip_threshold, threshold);
    atomic_fetch_add(&frameskip_changes, 1);
}

/* Off, then Auto, then 1 to 9 */
static void step_frameskip(int step)
{
    int order[FRAMESKIP_MAX + 2], count = 0, index = 0;

    order[count++] = 0;
    order[count++] = PCSX_BOARD_FRAMESKIP_AUTO;
    for (int n = 1; n <= FRAMESKIP_MAX; n++)
        order[count++] = n;
    for (int i = 0; i < count; i++)
        if (order[i] == atomic_load(&frameskip_frames))
            index = i;
    set_frameskip(order[(index + count + step) % count], atomic_load(&frameskip_threshold));
    /* Threshold shows only with Auto. */
    build_rows();
}

static void step_threshold(int step)
{
    int threshold = (int)atomic_load(&frameskip_threshold) + step * THRESHOLD_STEP;

    threshold = threshold < THRESHOLD_MIN ? THRESHOLD_MIN
            : threshold > THRESHOLD_MAX ? THRESHOLD_MAX : threshold;
    set_frameskip(atomic_load(&frameskip_frames), (unsigned)threshold);
}

static void toggle_mute(void)
{
    bool muted;

    if (p4_audio_mute(-1, &muted))
        p4_audio_mute(!muted, &muted);
}

/* The next or previous mode the board shows */
static void step_interlace(int step)
{
    unsigned modes = p4_board_interlace_modes();
    int mode = pcsx_board_interlace();

    for (int i = 0; i < PCSX_INTERLACE_MODES; i++)
    {
        mode = (mode + step + PCSX_INTERLACE_MODES) % PCSX_INTERLACE_MODES;
        if (modes >> mode & 1)
            break;
    }
    atomic_store(&interlace_mode, mode);
}
#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* 25, 50 and 100 percent in turn */
static void step_pad_opacity(bool right)
{
    unsigned opacity = p4_board_virtual_pad_opacity();

    if (right)
        opacity = opacity == 25 ? 50 : opacity == 50 ? 100 : 25;
    else
        opacity = opacity == 100 ? 50 : opacity == 50 ? 25 : 100;
    p4_board_set_virtual_pad_opacity(opacity);
}
#endif

/* Moves the cursor or changes the value under it. */
static void direction(uint16_t buttons)
{
    bool right = buttons & PCSX_SERIAL_RIGHT;
    int db;

    if (!menu.rows)
        return;
    if (buttons & (PCSX_SERIAL_UP | PCSX_SERIAL_DOWN))
        move_cursor((menu.cursor + (buttons & PCSX_SERIAL_UP ? menu.rows - 1 : 1)) % menu.rows);
    else if (menu.page == PAGE_GAMES)
    {
        /* Left and Right turn a page of names. */
        int rows = MENU_ROWS(MENU_GAMES_Y);
        int to = right ? menu.cursor + rows : menu.cursor - rows;
        move_cursor(to < 0 ? 0 : to >= menu.rows ? menu.rows - 1 : to);
    }
    else if (menu.items[menu.cursor] == ITEM_VOLUME)
        p4_audio_volume(right ? 1 : -1, &db);
    else if (menu.items[menu.cursor] == ITEM_MUTE)
        toggle_mute();
    else if (menu.items[menu.cursor] == ITEM_FRAMESKIP)
        step_frameskip(right ? 1 : -1);
    else if (menu.items[menu.cursor] == ITEM_THRESHOLD)
        step_threshold(right ? 1 : -1);
    else if (menu.items[menu.cursor] == ITEM_STALLS)
        atomic_store(&stalls_on, !atomic_load(&stalls_on));
    else if (menu.items[menu.cursor] == ITEM_INTERLACE)
        step_interlace(right ? 1 : -1);
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    else if (menu.items[menu.cursor] == ITEM_VIRTUAL_PAD)
        p4_board_set_virtual_pad(!p4_board_virtual_pad_enabled());
    else if (menu.items[menu.cursor] == ITEM_PAD_OPACITY)
        step_pad_opacity(right);
#endif
    else if (menu.items[menu.cursor] == ITEM_SLOT || menu.items[menu.cursor] == ITEM_SAVE
            || menu.items[menu.cursor] == ITEM_LOAD)
    {
        if (menu.pending != PENDING_NONE)
            return;
        menu.slot = (menu.slot + (right ? 1 : MENU_SLOTS - 1)) % MENU_SLOTS;
        menu.message[0] = '\0';
        read_slot();
    }
    else
        return;
    redraw();
}

static void request_state(bool load)
{
    char text[40];

    if (load && menu.slot_size < 0)
    {
        show("This slot is empty");
        return;
    }
    /* Keep the result across later console requests. */
    menu.ticket = pcsx_control_request_state(load, menu.slot, true);
    if (!menu.ticket)
    {
        show("Busy");
        return;
    }
    menu.pending = load ? PENDING_LOAD : PENDING_SAVE;
    menu.request_slot = menu.slot;
    snprintf(text, sizeof(text), "%s slot %u...", load ? "Loading" : "Saving", menu.slot);
    show(text);
}

/* A on the cursor row */
static void activate(void)
{
    if (!menu.rows)
        return;
    if (menu.page == PAGE_GAMES)
    {
        char folder[P4_GAME_NAME + 8];

        /* Saved for every boot; the board restarts. */
        snprintf(folder, sizeof(folder), "keep %s", menu.games[menu.cursor]);
        show("Starting...");
        p4_game(folder);
        show("Cannot start this game");
        return;
    }
    switch (menu.items[menu.cursor])
    {
    case ITEM_RESUME:
        resume();
        break;
    case ITEM_SAVE:
    case ITEM_LOAD:
        if (menu.pending == PENDING_NONE)
            request_state(menu.items[menu.cursor] == ITEM_LOAD);
        break;
    case ITEM_RESET:
        if (menu.pending != PENDING_NONE || !pcsx_control_request_reset())
            show("Busy");
        else
            /* The reset runs in the next frame. */
            resume();
        break;
    case ITEM_GAME_LIST:
        open_page(PAGE_GAMES);
        break;
    case ITEM_SETTINGS:
        open_page(PAGE_SETTINGS);
        break;
    case ITEM_MUTE:
        toggle_mute();
        redraw();
        break;
    default:
        break;
    }
}

/* Applies a finished save or load. */
static void poll_state(void)
{
    char text[40];
    esp_err_t result;

    /* Only this menu request's result */
    if (menu.pending == PENDING_NONE || !pcsx_control_result(menu.ticket, &result))
        return;
    bool load = menu.pending == PENDING_LOAD;
    menu.pending = PENDING_NONE;
    if (load && result == ESP_OK)
    {
        resume();
        return;
    }
    if (result == ESP_OK)
        snprintf(text, sizeof(text), "Saved slot %u", menu.request_slot);
    else if (load && result == PCSX_MEMCARD_NOT_SAVED)
        snprintf(text, sizeof(text), "Not loaded: card save failed");
    else
        snprintf(text, sizeof(text), "%s slot %u failed", load ? "Load" : "Save",
                menu.request_slot);
    if (menu.request_slot == menu.slot)
        read_slot();
    show(text);
}

static bool open_menu(uint16_t buttons)
{
    /* Opening stops the game, which would interrupt the range. The menu
       reads the card (game list, slot sizes) and saves states on it. */
    if (pcsx_profile_quiet() || !p4_sd_ready())
        return false;
    if (!menu.picture)
    {
        menu.picture = heap_caps_malloc(MENU_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        menu.saved = heap_caps_malloc(MENU_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        menu.games = heap_caps_malloc(MENU_GAMES * sizeof(*menu.games),
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!menu.picture || !menu.saved || !menu.games)
        {
            heap_caps_free(menu.picture);
            heap_caps_free(menu.saved);
            heap_caps_free(menu.games);
            menu.picture = menu.saved = NULL;
            menu.games = NULL;
            ESP_LOGW(TAG, "Menu unavailable: no memory");
            return false;
        }
    }
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    atomic_store(&touch_blocked, true);
    p4_board_virtual_pad_cancel();
#endif
    menu.was_running = pcsx_control_running();
    pcsx_control_set_running(false);
    /* The screen as it is, under the dimmed panel; black if not at hand */
    if (p4_lcd_menu_open(menu.saved) != ESP_OK)
        memset(menu.saved, 0, MENU_BYTES);
#if CONFIG_PCSX_P4_OSD
    /* Without its status bars: the live ones are drawn over the menu. */
    size_t bar_bytes = (size_t)P4_OSD_ROWS * p4_ui_width() * 2;
    memset(menu.saved, 0, bar_bytes);
    memset((uint8_t *)menu.saved + MENU_BYTES - bar_bytes, 0, bar_bytes);
#endif
    menu.open = true;
    menu.page = PAGE_MAIN;
    menu.depth = menu.cursor = menu.top = 0;
    menu.pending = PENDING_NONE;
    menu.message[0] = '\0';
    menu.held = buttons;
    menu.repeat = 0;
    menu.input_us = esp_timer_get_time();
    menu.game_count = p4_game_folders(menu.games, MENU_GAMES);
    menu.game_current = current_game();
    game_name();
    build_rows();
    read_slot();
    reset_marquee();
    redraw();
    return true;
}

bool p4_menu_toggle(uint16_t buttons)
{
    if (menu.open)
    {
        close_menu(true);
        return true;
    }
    return open_menu(buttons);
}

bool p4_menu_input(uint16_t buttons)
{
    if (!menu.open)
    {
        bool open = (buttons & MENU_OPEN_KEYS) == MENU_OPEN_KEYS
                && (closed_held & MENU_OPEN_KEYS) != MENU_OPEN_KEYS && pcsx_control_running();
        closed_held = buttons;
        return open && open_menu(buttons);
    }
    uint16_t pressed = buttons & ~menu.held;
    int64_t now = esp_timer_get_time();

    menu.held = buttons;
    menu.input_us = now;
    closed_held = buttons;
    if (pressed & PCSX_SERIAL_B)
    {
        if (!close_page())
            close_menu(true);
        return true;
    }
    if (pressed & PCSX_SERIAL_A)
    {
        activate();
        return true;
    }
    menu.repeat &= buttons;
    if (pressed & MENU_DIRECTIONS)
    {
        menu.repeat = pressed & MENU_DIRECTIONS;
        menu.repeat_us = now + MENU_REPEAT_DELAY_US;
        direction(menu.repeat);
    }
    return true;
}

void p4_menu_close(void)
{
    if (menu.open)
        close_menu(false);
}

bool p4_menu_active(void)
{
    return menu.open;
}

#if CONFIG_PCSX_P4_VIRTUAL_PAD
bool p4_menu_touch_blocked(void)
{
    return atomic_load(&touch_blocked);
}
#endif

void p4_menu_tick(void)
{
    int64_t now = esp_timer_get_time();

    if (!menu.open)
        return;
    poll_state();
    if (!menu.open)
        return;
    /* Buttons count as released once the host stops sending. */
    if (now - menu.input_us > PCSX_SERIAL_HOLD_US)
        menu.held = menu.repeat = 0;
    if (menu.repeat && now >= menu.repeat_us)
    {
        menu.repeat_us = now + MENU_REPEAT_US;
        direction(menu.repeat);
        return;
    }
    const char *name = menu.page == PAGE_MAIN ? menu.name
            : menu.page == PAGE_GAMES && menu.rows ? menu.games[menu.cursor] : NULL;
    int box = menu.page == PAGE_MAIN ? P4_UI_PANEL_W - 20
            : MENU_LIST_RIGHT - MENU_TEXT_X - (menu.cursor == menu.game_current
                    ? 2 * P4_FONT_WIDTH : 0);
    if (name && p4_ui_marquee_step(&menu.marquee, p4_ui_text_width(name), box, now))
        redraw();
}

void p4_menu_status(void)
{
    if (menu.open)
        ESP_LOGI(TAG, "Menu open, page=%s item=%s slot=%u", page_names[menu.page],
                menu.page == PAGE_GAMES ? (menu.rows ? menu.games[menu.cursor] : "none")
                : menu.rows ? item_names[menu.items[menu.cursor]] : "none", menu.slot);
}

#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* Applies the saved pad choices; without touch they are not read. */
static void pad_init(void)
{
    char text[8], *end;

    if (!p4_board_virtual_pad_available())
        return;
    pad_saved = p4_setting_get("virtual_pad", text, sizeof(text)) && !strcmp(text, "on");
    p4_board_set_virtual_pad(pad_saved);
    pad_opacity_saved = 25;
    if (p4_setting_get("virtual_pad_opacity", text, sizeof(text)))
    {
        long n = strtol(text, &end, 10);
        if (end != text && !*end && (n == 25 || n == 50 || n == 100))
            pad_opacity_saved = (unsigned)n;
    }
    p4_board_set_virtual_pad_opacity(pad_opacity_saved);
}
#endif

void p4_menu_init(void)
{
    char text[8], *end;

    frames_saved = 0;
    if (p4_setting_get("frameskip", text, sizeof(text)))
    {
        long n = strtol(text, &end, 10);
        if (!strcmp(text, "auto"))
            frames_saved = PCSX_BOARD_FRAMESKIP_AUTO;
        else if (end != text && !*end && n >= 1 && n <= FRAMESKIP_MAX)
            frames_saved = (int)n;
    }
    threshold_saved = THRESHOLD_DEFAULT;
    if (p4_setting_get("frameskip_threshold", text, sizeof(text)))
    {
        long n = strtol(text, &end, 10);
        if (end != text && !*end && n >= THRESHOLD_MIN && n <= THRESHOLD_MAX)
            threshold_saved = (unsigned)n / THRESHOLD_STEP * THRESHOLD_STEP;
    }
    set_frameskip(frames_saved, threshold_saved);
    stalls_saved = !p4_setting_get("stalls", text, sizeof(text)) || strcmp(text, "off");
    atomic_store(&stalls_on, stalls_saved);
    /* A saved mode this board does not show gives the default. */
    char key[12];
    interlace_saved = interlace_default();
    if (p4_setting_get("interlace", key, sizeof(key)))
        for (int i = 0; i < PCSX_INTERLACE_MODES; i++)
            if (!strcmp(key, interlace_keys[i]) && p4_board_interlace_modes() >> i & 1)
                interlace_saved = i;
    atomic_store(&interlace_mode, interlace_saved);
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    pad_init();
#endif
}

static void save(const char *key, const char *value)
{
    int64_t start = esp_timer_get_time();

    if (p4_setting_set(key, value))
        ESP_LOGI(TAG, "Setting %s=%s saved in %u ms", key, value,
                (unsigned)((esp_timer_get_time() - start + 500) / 1000));
}

#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* Saves a changed pad choice; without touch the choices keep their
   defaults, so nothing is saved. */
static void pad_upkeep(void)
{
    bool pad = p4_board_virtual_pad_enabled();
    unsigned opacity = p4_board_virtual_pad_opacity();
    char text[12];

    if ((pad == pad_saved && opacity == pad_opacity_saved) || pcsx_profile_quiet())
        return;
    pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
    if (pad != pad_saved)
    {
        save("virtual_pad", pad ? "on" : "off");
        pad_saved = pad;
    }
    if (opacity != pad_opacity_saved)
    {
        snprintf(text, sizeof(text), "%u", opacity);
        save("virtual_pad_opacity", text);
        pad_opacity_saved = opacity;
    }
}
#endif

void p4_menu_upkeep(void)
{
    int frames = atomic_load(&frameskip_frames);
    unsigned threshold = atomic_load(&frameskip_threshold);
    bool stalls = atomic_load(&stalls_on);
    int interlace = atomic_load(&interlace_mode);
    char text[12];

#if CONFIG_PCSX_P4_VIRTUAL_PAD
    pad_upkeep();
#endif
    if ((frames == frames_saved && threshold == threshold_saved && stalls == stalls_saved
            && interlace == interlace_saved) || pcsx_profile_quiet())
        return;
    pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
    if (frames != frames_saved)
    {
        if (frames == PCSX_BOARD_FRAMESKIP_AUTO)
            snprintf(text, sizeof(text), "auto");
        else if (frames)
            snprintf(text, sizeof(text), "%d", frames);
        else
            snprintf(text, sizeof(text), "off");
        save("frameskip", text);
        frames_saved = frames;
    }
    if (threshold != threshold_saved)
    {
        snprintf(text, sizeof(text), "%u", threshold);
        save("frameskip_threshold", text);
        threshold_saved = threshold;
    }
    if (stalls != stalls_saved)
    {
        save("stalls", stalls ? "on" : "off");
        stalls_saved = stalls;
    }
    if (interlace != interlace_saved)
    {
        save("interlace", interlace_keys[interlace]);
        interlace_saved = interlace;
    }
}

int pcsx_board_frameskip(unsigned *threshold, uint32_t *changes)
{
    *threshold = atomic_load(&frameskip_threshold);
    if (changes)
        *changes = atomic_load(&frameskip_changes);
    return atomic_load(&frameskip_frames);
}

bool pcsx_board_stalls(void)
{
    return atomic_load(&stalls_on);
}

/* The board default until p4_menu_init() */
enum pcsx_interlace pcsx_board_interlace(void)
{
    int mode = atomic_load(&interlace_mode);

    return mode < 0 ? interlace_default() : (enum pcsx_interlace)mode;
}

#else

bool p4_menu_toggle(uint16_t buttons)
{
    return false;
}

bool p4_menu_input(uint16_t buttons)
{
    return false;
}

void p4_menu_close(void)
{
}

bool p4_menu_active(void)
{
    return false;
}

#if CONFIG_PCSX_P4_VIRTUAL_PAD
bool p4_menu_touch_blocked(void)
{
    return false;
}
#endif

void p4_menu_tick(void)
{
}

void p4_menu_status(void)
{
}

void p4_menu_init(void)
{
}

void p4_menu_upkeep(void)
{
}

int pcsx_board_frameskip(unsigned *threshold, uint32_t *changes)
{
    *threshold = 0;
    if (changes)
        *changes = 0;
    return 0;
}

bool pcsx_board_stalls(void)
{
    return true;
}

enum pcsx_interlace pcsx_board_interlace(void)
{
    return interlace_default();
}

#endif
