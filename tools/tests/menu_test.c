/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_menu.c with fakes for the run state, the request
   queue, the speaker, the card, the settings file and the LCD: pages, rows,
   the cursor and its repeat, values, actions and their results, the
   frame rate and its storage, Select+Start, and what the picture shows. */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4_board.h"
#include "pcsx_control.h"
#include "pcsx_png.h"
#include "pcsx_profile.h"

static bool running = true, quiet, state_busy, last_load, last_keep;
static unsigned stops, resumes, state_requests, resets, last_slot;
static char last_log[160];
static uint32_t tickets;
static struct
{
    uint32_t ticket;
    esp_err_t result;
} done[16];
static unsigned done_count;

static void complete(uint32_t ticket, esp_err_t result)
{
    assert(done_count < 16);
    done[done_count].ticket = ticket;
    done[done_count++].result = result;
}

void pcsx_control_set_running(bool value)
{
    running = value;
    if (value)
        resumes++;
    else
        stops++;
}

bool pcsx_control_running(void)
{
    return running;
}

uint32_t pcsx_control_request_state(bool load, unsigned slot, bool keep)
{
    if (state_busy)
        return 0;
    state_requests++;
    last_load = load;
    last_slot = slot;
    last_keep = keep;
    return ++tickets;
}

uint32_t pcsx_control_request_reset(void)
{
    if (state_busy)
        return 0;
    resets++;
    return ++tickets;
}

bool pcsx_control_result(uint32_t ticket, esp_err_t *result)
{
    for (unsigned i = 0; i < done_count; i++)
        if (done[i].ticket == ticket)
        {
            *result = done[i].result;
            return true;
        }
    return false;
}

/* The game hold (MENU_HOLD_MS): one holder; refused when hold_busy */
static bool hold_busy, game_held;
static unsigned holds, releases;

bool pcsx_control_hold(uint32_t timeout_ms)
{
    assert(timeout_ms == 2000);
    if (hold_busy || game_held)
        return false;
    game_held = true;
    holds++;
    return true;
}

void pcsx_control_release(void)
{
    assert(game_held);
    game_held = false;
    releases++;
}

bool pcsx_profile_quiet(void)
{
    return quiet;
}

static unsigned disturbs;
void pcsx_profile_disturb(enum pcsx_profile_disturbance event)
{
    assert(event == PCSX_PROFILE_COMMAND);
    disturbs++;
}

/* The settings file, including the old rate keys. */
static char setting_rate[16], setting_threshold[16], legacy_rate[16], legacy_threshold[16],
        setting_stalls[16],
        setting_interlace[16], setting_slot[16], setting_auto_save[16], setting_auto_load[16],
        setting_approx[16], setting_flat_diff[16];
static unsigned setting_writes;
static bool setting_fails;

static char *setting(const char *key)
{
    return !strcmp(key, "frame_rate") ? setting_rate
            : !strcmp(key, "frame_rate_threshold") ? setting_threshold
            : !strcmp(key, "frameskip") ? legacy_rate
            : !strcmp(key, "frameskip_threshold") ? legacy_threshold
            : !strcmp(key, "stalls") ? setting_stalls
            : !strcmp(key, "interlace") ? setting_interlace
            : !strcmp(key, "state_slot") ? setting_slot
            : !strcmp(key, "state_auto_save") ? setting_auto_save
            : !strcmp(key, "state_auto_load") ? setting_auto_load
            : !strcmp(key, "gpu_approx") ? setting_approx
            : !strcmp(key, "gpu_flat_diff") ? setting_flat_diff : NULL;
}

bool p4_setting_get(const char *key, char *value, size_t size)
{
    const char *text = setting(key) ? setting(key) : "";
    if (!text[0] || strlen(text) >= size)
        return false;
    strcpy(value, text);
    return true;
}

bool p4_setting_set(const char *key, const char *value)
{
    char *text = setting(key);
    assert(text && strlen(value) < sizeof(setting_rate));
    if (setting_fails)
        return false;
    strcpy(text, value);
    setting_writes++;
    return true;
}

void mock_log(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vsnprintf(last_log, sizeof(last_log), format, args);
    va_end(args);
}

static int64_t now_us = 1000000;
int64_t esp_timer_get_time(void)
{
    return now_us;
}

/* no_pictures: only the picture buffers fail. */
static bool no_memory, no_pictures;
void *heap_caps_malloc(size_t size, unsigned caps)
{
    return no_memory || (no_pictures && size == 120 * 90 * 2) ? NULL : malloc(size);
}

void heap_caps_free(void *p)
{
    free(p);
}

/* The 480-line modes of the board and its panel rows: a 240-line panel at
   first */
static unsigned interlace_modes = 1u << PCSX_INTERLACE_DISCARD | 1u << PCSX_INTERLACE_BOB;
static unsigned panel_rows = 240;

unsigned p4_board_interlace_modes(void)
{
    return interlace_modes;
}

void pcsx_board_panel_info(struct pcsx_panel *panel)
{
    *panel = (struct pcsx_panel){.width = panel_rows * 4 / 3, .height = panel_rows};
}

/* The speaker, and whether it plays ("audio on") */
static bool speaker_on = true, speaker_plays = true;
static int volume = -6;
bool p4_audio_state(bool *on, const char **stretch)
{
    if (!speaker_on)
        return false;
    *on = speaker_plays;
    *stretch = "wsola";
    return true;
}
/* Mute, as the audio driver keeps it */
static bool mute_on;
static unsigned mute_sets;
bool p4_audio_mute(int on, bool *state)
{
    if (!speaker_on)
        return false;
    if (on >= 0)
    {
        mute_on = on;
        mute_sets++;
    }
    *state = mute_on;
    return true;
}
bool p4_audio_volume(int steps, int *db)
{
    if (!speaker_on)
        return false;
    volume += 3 * steps;
    volume = volume > 0 ? 0 : volume < -60 ? -60 : volume;
    *db = volume;
    return true;
}

/* The card: game folders, this boot's game and the state files */
static const char *folders[] = {
    "Gran Turismo 2 - Arcade Mode [NTSC-U] [SCUS-94455]", "Mr. Driller (USA)", "T3",
    "Ape Escape", "Bust A Move 4", "Crash", "Driver", "Final Fantasy VII", "Gex", "Hogs",
};
static int folder_count = 3;
static unsigned folder_reads;
static bool card_ready = true;

bool p4_sd_ready(void)
{
    return card_ready;
}
static char game_path[256] = "/sdcard/roms/Mr. Driller (USA)/Mr. Driller (USA).cue";
static long sizes[11] = {-1, 2167850, -1, -1, -1, -1, -1, -1, -1, 300, -1};
static char started[200];
/* Slots with a picture, as rows of one color each, and the reads */
static unsigned pictures, picture_reads;
static uint8_t picture_rows[PCSX_PNG_RAW_BYTES];

int p4_game_folders(char (*names)[P4_GAME_NAME], int max)
{
    int count = folder_count < max ? folder_count : max;

    folder_reads++;

    for (int i = 0; i < count; i++)
        snprintf(names[i], P4_GAME_NAME, "%s", folders[i]);
    return count;
}

const char *p4_game_path(void)
{
    return game_path;
}

long p4_state_size(unsigned slot)
{
    assert(slot <= 10);
    return sizes[slot];
}

size_t p4_state_picture_bytes(void)
{
    return 1000;
}

/* Slot n: red n * 20 + row, green 0x80 + column / 2, blue 0xff */
const uint8_t *p4_state_picture(unsigned slot, uint8_t *work)
{
    assert(slot <= 10 && work && sizes[slot] >= 0);
    picture_reads++;
    if (!(pictures >> slot & 1))
        return NULL;
    for (int y = 0; y < PCSX_PNG_HEIGHT; y++)
        for (int x = 0; x < PCSX_PNG_WIDTH; x++)
        {
            uint8_t *p = picture_rows + y * PCSX_PNG_ROW_BYTES + 1 + x * 3;
            p[0] = slot * 20 + y;
            p[1] = 0x80 + x / 2;
            p[2] = 0xff;
        }
    return picture_rows;
}

/* The game change: the folder, and an auto save failure to show */
static bool auto_save_fails;
void p4_game_change(const char *folder, void (*notice)(const char *message))
{
    assert(game_held);
    snprintf(started, sizeof(started), "%s", folder);
    if (auto_save_fails)
        notice("Auto save failed");
}

/* The LCD: what the panel shows and the menu mode */
#define PICTURE_PIXELS (320 * 240)
static uint16_t shown[PICTURE_PIXELS];
static bool menu_mode, capture_fails;
static unsigned presents, opens, closes;
static const uint16_t *closed_with;
/* The game picture under the menu */
#define GAME_COLOR 0x8410

esp_err_t p4_lcd_menu_open(uint16_t *saved)
{
    assert(!menu_mode);
    menu_mode = true;
    opens++;
    if (capture_fails)
        return -1;
    for (int i = 0; i < PICTURE_PIXELS; i++)
        saved[i] = GAME_COLOR;
    return ESP_OK;
}

esp_err_t p4_lcd_menu_present(const uint16_t *picture)
{
    assert(menu_mode);
    memcpy(shown, picture, sizeof(shown));
    presents++;
    return ESP_OK;
}

void p4_lcd_menu_close(const uint16_t *saved)
{
    assert(menu_mode);
    menu_mode = false;
    closes++;
    closed_with = saved;
}

#include "sdkconfig.h"
#if CONFIG_PCSX_GPU_APPROX
/* pcsx_control.c's GPU approx mode */
static enum pcsx_gpu_approx approx_mode;

void pcsx_control_set_gpu_approx(enum pcsx_gpu_approx mode)
{
    approx_mode = mode;
}

enum pcsx_gpu_approx pcsx_control_gpu_approx(void)
{
    return approx_mode;
}

/* and its Flat Max Diff, clamped to 0..255 as there */
static int flat_diff = 16;

void pcsx_control_set_gpu_approx_flat(int max_diff)
{
    flat_diff = max_diff < 0 ? 0 : max_diff > 255 ? 255 : max_diff;
}

int pcsx_control_gpu_approx_flat(void)
{
    return flat_diff;
}
#endif

#include "p4_menu.c"

/* Auto Save and Auto Load on the settings page with CONFIG_PCSX_STATE_AUTO */
#define AUTO_ROWS (STATE_AUTO ? 2 : 0)
/* GPU Approx and Flat Max Diff after Interlace with CONFIG_PCSX_GPU_APPROX */
#if CONFIG_PCSX_GPU_APPROX
#define APPROX_ROWS 2
#else
#define APPROX_ROWS 0
#endif

static uint16_t pixel(int x, int y)
{
    return shown[y * 320 + x];
}

/* Whether any pixel of a text line holds the color */
static bool line_has(int y, int x0, int x1, uint16_t color)
{
    for (int row = y; row < y + P4_FONT_HEIGHT; row++)
        for (int x = x0; x < x1; x++)
            if (pixel(x, row) == color)
                return true;
    return false;
}

/* Whether the text was drawn at x, y in the color, as p4_ui_text draws it */
static bool text_at(int x, int y, const char *text, uint16_t color)
{
    static uint16_t expect[PICTURE_PIXELS];

    memcpy(expect, shown, sizeof(expect));
    p4_ui_text(expect, x, y, text, 40, color);
    return !memcmp(expect, shown, sizeof(expect));
}

/* A press and its release, as two messages */
static void press(uint16_t buttons)
{
    assert(p4_menu_input(buttons));
    p4_menu_input(0);
}

static enum item item(void)
{
    assert(menu.page != PAGE_GAMES);
    return menu.items[menu.cursor];
}

static void go_to(enum item wanted)
{
    for (int i = 0; i < menu.rows && item() != wanted; i++)
        press(PCSX_SERIAL_DOWN);
    assert(item() == wanted);
}

static void open(void)
{
    running = true;
    assert(p4_menu_toggle(0) && menu.open && !running && menu_mode);
}

static void test_open_and_rows(void)
{
    unsigned stops0 = stops;

    open();
    assert(stops == stops0 + 1 && presents == 1 && opens == 1);
    /* Main page rows, in order */
    static const enum item main_rows[] = {ITEM_RESUME, ITEM_SLOT, ITEM_SAVE, ITEM_LOAD,
        ITEM_RESET, ITEM_GAME_LIST, ITEM_SETTINGS};
    assert(menu.rows == 7 && !memcmp(menu.items, main_rows, sizeof(main_rows)));
    assert(!strcmp(menu.name, "Mr. Driller (USA)") && menu.game_count == 3);
    assert(menu.game_current == 1);
    /* The title, the game name, the help line and the slot box */
    assert(text_at(MENU_TEXT_X, MENU_TITLE_Y, MENU_TITLE, P4_UI_COLOR_TITLE));
    assert(text_at(MENU_TEXT_X, MENU_TITLE_Y + 16, "Mr. Driller (USA)", P4_UI_COLOR_DIM));
    assert(text_at(MENU_TEXT_X, MENU_FOOTER_Y, "A: OK  B: Back  Left/Right: Change",
            P4_UI_COLOR_DIM));
    assert(text_at(MENU_TEXT_X, MENU_LIST_Y, "Resume", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_LIST_RIGHT - 5 * 7, MENU_LIST_Y + 16, "< 0 >", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_LIST_RIGHT - 7, MENU_LIST_Y + 5 * 16, ">", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_BOX_X, MENU_LIST_Y - 2 + MENU_BOX_H + 4, "Slot 0", P4_UI_COLOR_DIM));
    assert(line_has(MENU_LIST_Y - 2 + (MENU_BOX_H - 13) / 2, MENU_BOX_X, MENU_BOX_X + 120,
            P4_UI_COLOR_DIM));
    /* Backdrop: the game dimmed, then the panel; the cursor row tinted */
    uint16_t backdrop = (GAME_COLOR >> 1) & 0x7bef;
    uint16_t panel = p4_ui_blend(backdrop, P4_UI_COLOR_PANEL);
    assert(pixel(5, 5) == backdrop && pixel(P4_UI_PANEL_X, 100) == P4_UI_COLOR_BORDER);
    assert(pixel(26, MENU_LIST_Y - 2) == p4_ui_blend(panel, P4_UI_COLOR_CURSOR));
    assert(pixel(26, MENU_LIST_Y + 14) == panel);
    assert(pixel(MENU_LIST_RIGHT + 3, MENU_LIST_Y) == p4_ui_blend(panel,
            P4_UI_COLOR_CURSOR));
    assert(pixel(MENU_LIST_RIGHT + 4, MENU_LIST_Y) == panel);
    p4_menu_status();
    assert(!strcmp(last_log, "Menu open, page=Main item=Resume slot=0"));
    /* Home closes and restores the run state from before. */
    assert(p4_menu_toggle(0) && !menu.open && running && closes == 1);
    assert(closed_with == menu.saved);
    last_log[0] = '\0';
    p4_menu_status();
    assert(!last_log[0]);

    /* Without games there is no Game List. */
    speaker_on = false;
    folder_count = 0;
    open();
    assert(menu.rows == 6 && menu.items[4] == ITEM_RESET && menu.items[5] == ITEM_SETTINGS);
    p4_menu_close();
    assert(!menu.open && !running);
    speaker_on = true;
    folder_count = 3;
    /* A stopped game stays stopped after Back on the main page. */
    running = false;
    assert(p4_menu_toggle(0));
    press(PCSX_SERIAL_B);
    assert(!menu.open && !running);
}

static void test_cursor_and_repeat(void)
{
    open();
    /* Up from the first row wraps to the last; Down wraps back. */
    press(PCSX_SERIAL_UP);
    assert(menu.cursor == 6 && item() == ITEM_SETTINGS);
    press(PCSX_SERIAL_DOWN);
    assert(menu.cursor == 0);
    /* Held: the first repeat after 300 ms, then every 80 ms */
    assert(p4_menu_input(PCSX_SERIAL_DOWN) && menu.cursor == 1);
    now_us += 299999;
    p4_menu_tick();
    assert(menu.cursor == 1);
    now_us += 1;
    p4_menu_tick();
    assert(menu.cursor == 2);
    now_us += 79999;
    p4_menu_tick();
    assert(menu.cursor == 2);
    now_us += 1;
    p4_menu_tick();
    assert(menu.cursor == 3);
    /* The host keeps sending the held buttons. */
    assert(p4_menu_input(PCSX_SERIAL_DOWN) && menu.cursor == 3);
    now_us += 80000;
    p4_menu_tick();
    assert(menu.cursor == 4);
    /* Released: no more moves */
    assert(p4_menu_input(0));
    now_us += 1000000;
    p4_menu_tick();
    assert(menu.cursor == 4);
    /* Without messages, held buttons count as released after 500 ms. */
    assert(p4_menu_input(PCSX_SERIAL_UP) && menu.cursor == 3);
    now_us += 500001;
    p4_menu_tick();
    assert(menu.cursor == 3 && !menu.held);
    now_us += 1000000;
    p4_menu_tick();
    assert(menu.cursor == 3);
    p4_menu_close();
}

static void test_slot_save_load_reset(void)
{
    open();
    go_to(ITEM_SLOT);
    /* Auto comes before 0: Left from 0 gives Auto, then 9; Right goes back.
       The box reads each slot: Empty, its picture, or No picture and the
       size. */
    pictures = 1u << 1;
    press(PCSX_SERIAL_LEFT);
    assert(menu.slot == MENU_AUTO_SLOT && menu.slot_size == -1 && !menu.slot_picture);
    assert(text_at(MENU_LIST_RIGHT - 8 * 7, MENU_LIST_Y + 16, "< Auto >", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_BOX_X, MENU_LIST_Y - 2 + MENU_BOX_H + 4, "Slot Auto",
            P4_UI_COLOR_DIM));
    assert(line_has(MENU_LIST_Y - 2 + (MENU_BOX_H - 13) / 2, MENU_BOX_X, MENU_BOX_X + 120,
            P4_UI_COLOR_DIM));
    press(PCSX_SERIAL_LEFT);
    assert(menu.slot == 9 && menu.slot_size == 300 && !menu.slot_picture);
    assert(text_at(MENU_LIST_RIGHT - 5 * 7, MENU_LIST_Y + 16, "< 9 >", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_BOX_X, MENU_LIST_Y - 2 + MENU_BOX_H + 4, "Slot 9", P4_UI_COLOR_DIM));
    int text_x = MENU_BOX_X + (MENU_BOX_W - p4_ui_text_width("No picture")) / 2;
    int text_y = MENU_LIST_Y - 2 + (MENU_BOX_H - P4_FONT_HEIGHT) / 2 - P4_UI_LINE / 2;
    assert(text_at(text_x, text_y, "No picture", P4_UI_COLOR_DIM));
    text_x = MENU_BOX_X + (MENU_BOX_W - p4_ui_text_width("1 KiB")) / 2;
    assert(text_at(text_x, text_y + P4_UI_LINE, "1 KiB", P4_UI_COLOR_DIM));
    press(PCSX_SERIAL_RIGHT);
    assert(menu.slot == MENU_AUTO_SLOT);
    press(PCSX_SERIAL_RIGHT);
    assert(menu.slot == 0);
    unsigned reads = picture_reads;
    press(PCSX_SERIAL_RIGHT);
    assert(menu.slot == 1 && menu.slot_size == 2167850 && menu.slot_picture);
    assert(picture_reads == reads + 1);
    /* The picture at 3/4 fills the box: box pixel x, y from picture pixel
       x * 4 / 3, y * 4 / 3 */
    for (int y = 0; y < MENU_BOX_H; y++)
        for (int x = 0; x < MENU_BOX_W; x++)
        {
            unsigned red = 20 + y * 4 / 3, green = 0x80 + x * 4 / 3 / 2;
            uint16_t color = (red >> 3) << 11 | (green >> 2) << 5 | 0xff >> 3;
            assert(pixel(MENU_BOX_X + x, MENU_LIST_Y - 2 + y) == color);
        }
    assert(pixel(MENU_BOX_X - 1, MENU_LIST_Y - 3) == P4_UI_COLOR_BORDER);
    assert(pixel(MENU_BOX_X + MENU_BOX_W, MENU_LIST_Y - 2 + MENU_BOX_H) == P4_UI_COLOR_BORDER);
    /* The slot also changes on Save State and Load State. */
    go_to(ITEM_SAVE);
    press(PCSX_SERIAL_RIGHT);
    assert(menu.slot == 2 && menu.slot_size == -1);

    /* Save: queued with its result kept, then the result in the footer */
    press(PCSX_SERIAL_A);
    assert(state_requests == 1 && !last_load && last_slot == 2 && last_keep);
    assert(!strcmp(menu.message, "Saving slot 2..."));
    assert(text_at(MENU_TEXT_X, MENU_FOOTER_Y, "Saving slot 2...", P4_UI_COLOR_TITLE));
    /* While it runs, the slot does not change and A does not queue again. */
    press(PCSX_SERIAL_RIGHT);
    press(PCSX_SERIAL_A);
    assert(menu.slot == 2 && state_requests == 1);
    p4_menu_tick();
    assert(menu.pending == PENDING_SAVE);
    sizes[2] = 1000;
    pictures |= 1u << 2;
    complete(tickets, ESP_OK);
    p4_menu_tick();
    assert(menu.pending == PENDING_NONE && !strcmp(menu.message, "Saved slot 2"));
    assert(menu.slot_size == 1000 && menu.slot_picture && menu.open);
    /* A full queue answers Busy; a failed save is reported. */
    state_busy = true;
    press(PCSX_SERIAL_A);
    assert(!strcmp(menu.message, "Busy") && state_requests == 1);
    state_busy = false;
    press(PCSX_SERIAL_A);
    complete(tickets, -1);
    p4_menu_tick();
    assert(!strcmp(menu.message, "Save slot 2 failed"));
    /* A slot change clears the message. */
    press(PCSX_SERIAL_RIGHT);
    assert(menu.slot == 3 && !menu.message[0]);

    /* Load: an empty slot is not queued. */
    go_to(ITEM_LOAD);
    unsigned requests = state_requests;
    press(PCSX_SERIAL_A);
    assert(!strcmp(menu.message, "This slot is empty") && state_requests == requests);
    press(PCSX_SERIAL_LEFT);
    press(PCSX_SERIAL_A);
    assert(last_load && last_slot == 2 && !strcmp(menu.message, "Loading slot 2..."));
    complete(tickets, -1);
    p4_menu_tick();
    assert(menu.open && !strcmp(menu.message, "Load slot 2 failed"));
    /* A load stopped because the memory card could not be stored. */
    press(PCSX_SERIAL_A);
    complete(tickets, PCSX_MEMCARD_NOT_SAVED);
    p4_menu_tick();
    assert(menu.open && !strcmp(menu.message, "Not loaded: card save failed"));
    /* A loaded state resumes the game. */
    press(PCSX_SERIAL_A);
    complete(tickets, ESP_OK);
    p4_menu_tick();
    assert(!menu.open && running && !menu_mode);

    /* Reset runs in the next frame: the menu closes and the game runs. */
    open();
    go_to(ITEM_RESET);
    state_busy = true;
    press(PCSX_SERIAL_A);
    assert(menu.open && !strcmp(menu.message, "Busy") && !resets);
    state_busy = false;
    press(PCSX_SERIAL_A);
    assert(resets == 1 && !menu.open && running);
    /* Resume does the same without a request. */
    open();
    unsigned resumes0 = resumes;
    press(PCSX_SERIAL_A);
    assert(!menu.open && running && resumes == resumes0 + 1);
    /* The slot is kept for the next opening. */
    open();
    assert(menu.slot == 2 && menu.cursor == 0 && menu.slot_picture);
    /* The picture buffers live while the menu is open. */
    assert(menu.thumb && menu.picture_work);
    p4_menu_close();
    assert(!menu.thumb && !menu.picture_work);
    /* Without memory for them the box has no picture. */
    no_pictures = true;
    open();
    assert(menu.slot == 2 && !menu.slot_picture && !menu.thumb && !menu.picture_work);
    p4_menu_close();
    no_pictures = false;

    /* The auto slot: saved and loaded as the others */
    open();
    go_to(ITEM_SAVE);
    press(PCSX_SERIAL_LEFT);
    press(PCSX_SERIAL_LEFT);
    press(PCSX_SERIAL_LEFT);
    assert(menu.slot == MENU_AUTO_SLOT);
    press(PCSX_SERIAL_A);
    assert(!last_load && last_slot == MENU_AUTO_SLOT && !strcmp(menu.message, "Saving slot Auto..."));
    sizes[MENU_AUTO_SLOT] = 4000;
    complete(tickets, ESP_OK);
    p4_menu_tick();
    assert(!strcmp(menu.message, "Saved slot Auto") && menu.slot_size == 4000);
    go_to(ITEM_LOAD);
    press(PCSX_SERIAL_A);
    assert(last_load && last_slot == MENU_AUTO_SLOT && !strcmp(menu.message, "Loading slot Auto..."));
    complete(tickets, -1);
    p4_menu_tick();
    assert(!strcmp(menu.message, "Load slot Auto failed"));
    /* The slot choice is saved between frames: "auto" or the digit */
    p4_menu_close();
    p4_menu_upkeep();
    assert(!strcmp(setting_slot, "auto"));
    open();
    go_to(ITEM_SLOT);
    press(PCSX_SERIAL_RIGHT);
    press(PCSX_SERIAL_RIGHT);
    press(PCSX_SERIAL_RIGHT);
    assert(menu.slot == 2);
    p4_menu_close();
    quiet = true;
    p4_menu_upkeep();
    assert(!strcmp(setting_slot, "auto"));
    quiet = false;
    p4_menu_upkeep();
    assert(!strcmp(setting_slot, "2"));
    /* Read at boot */
    strcpy(setting_slot, "auto");
    p4_menu_init();
    open();
    assert(menu.slot == MENU_AUTO_SLOT);
    p4_menu_close();
    for (int i = 0; i < 4; i++)
    {
        static const char *const bad[] = {"10", "-1", "Auto", "2x"};
        strcpy(setting_slot, bad[i]);
        p4_menu_init();
        open();
        assert(menu.slot == 0);
        p4_menu_close();
    }
    strcpy(setting_slot, "2");
    p4_menu_init();
    open();
    assert(menu.slot == 2);
    p4_menu_close();
    setting_writes = 0;
}

/* Auto Save (on at first) and Auto Load (off), saved between frames; with
   CONFIG_PCSX_STATE_AUTO off neither shows nor runs. */
static void test_state_auto(void)
{
    bool save, load;

    p4_menu_init();
    pcsx_board_state_auto(&save, &load);
    assert(save == STATE_AUTO && !load);
    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    bool shown = false;
    for (int i = 0; i < menu.rows; i++)
        shown |= menu.items[i] == ITEM_AUTO_SAVE || menu.items[i] == ITEM_AUTO_LOAD;
    assert(shown == STATE_AUTO);
    if (STATE_AUTO)
    {
        go_to(ITEM_AUTO_SAVE);
        int y = MENU_LIST_Y + (menu.cursor - menu.top) * 16;
        assert(text_at(MENU_TEXT_X, y, "Auto Save", P4_UI_COLOR_TEXT));
        assert(text_at(MENU_WIDE_RIGHT - 6 * 7, y, "< On >", P4_UI_COLOR_TEXT));
        press(PCSX_SERIAL_RIGHT);
        assert(text_at(MENU_WIDE_RIGHT - 7 * 7, y, "< Off >", P4_UI_COLOR_TEXT));
        go_to(ITEM_AUTO_LOAD);
        y = MENU_LIST_Y + (menu.cursor - menu.top) * 16;
        assert(text_at(MENU_TEXT_X, y, "Auto Load", P4_UI_COLOR_TEXT));
        assert(text_at(MENU_WIDE_RIGHT - 7 * 7, y, "< Off >", P4_UI_COLOR_TEXT));
        press(PCSX_SERIAL_LEFT);
        assert(text_at(MENU_WIDE_RIGHT - 6 * 7, y, "< On >", P4_UI_COLOR_TEXT));
        pcsx_board_state_auto(&save, &load);
        assert(!save && load);
    }
    p4_menu_close();
    p4_menu_upkeep();
    if (STATE_AUTO)
        assert(!strcmp(setting_auto_save, "off") && !strcmp(setting_auto_load, "on")
                && setting_writes == 2);
    else
        assert(!setting_writes);
    /* Read at boot; other values give the defaults. */
    strcpy(setting_auto_save, "off");
    strcpy(setting_auto_load, "on");
    p4_menu_init();
    pcsx_board_state_auto(&save, &load);
    assert(!save && load == STATE_AUTO);
    strcpy(setting_auto_save, "no");
    strcpy(setting_auto_load, "yes");
    p4_menu_init();
    pcsx_board_state_auto(&save, &load);
    assert(save == STATE_AUTO && !load);
    p4_menu_upkeep();
    setting_slot[0] = setting_auto_save[0] = setting_auto_load[0] = '\0';
    p4_menu_init();

    /* Before a game change, with no frame run: the choices are written at
       once; a failed write is reported. */
    open();
    go_to(ITEM_SLOT);
    press(PCSX_SERIAL_LEFT);
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    if (STATE_AUTO)
    {
        go_to(ITEM_AUTO_SAVE);
        press(PCSX_SERIAL_RIGHT);
        go_to(ITEM_AUTO_LOAD);
        press(PCSX_SERIAL_RIGHT);
    }
    assert(p4_menu_settings_save());
    p4_menu_close();
    p4_menu_init();
    pcsx_board_state_auto(&save, &load);
    assert(!save && load == STATE_AUTO);
    open();
    assert(menu.slot == MENU_AUTO_SLOT);
    /* Nothing changed: nothing written */
    unsigned writes = setting_writes;
    assert(p4_menu_settings_save() && setting_writes == writes);
    /* A failed held save is reported; the next one writes the choice. */
    go_to(ITEM_SLOT);
    press(PCSX_SERIAL_RIGHT);
    setting_fails = true;
    assert(!p4_menu_settings_save() && !strcmp(setting_slot, "auto"));
    setting_fails = false;
    assert(p4_menu_settings_save() && !strcmp(setting_slot, "0"));
    p4_menu_close();
    /* A write that failed between frames is not tried again there, but
       the held save before a restart writes it; the next boot reads it. */
    if (STATE_AUTO)
    {
        open();
        go_to(ITEM_SETTINGS);
        press(PCSX_SERIAL_A);
        go_to(ITEM_AUTO_LOAD);
        press(PCSX_SERIAL_RIGHT);
        p4_menu_close();
        setting_fails = true;
        p4_menu_upkeep();
        setting_fails = false;
        writes = setting_writes;
        p4_menu_upkeep();
        assert(setting_writes == writes && !strcmp(setting_auto_load, "on"));
        assert(p4_menu_settings_save() && !strcmp(setting_auto_load, "off"));
        assert(setting_writes == writes + 1);
        p4_menu_init();
        pcsx_board_state_auto(&save, &load);
        assert(!load);
    }
    /* The slot of the earlier tests */
    strcpy(setting_slot, "2");
    setting_auto_save[0] = setting_auto_load[0] = '\0';
    p4_menu_init();
    setting_writes = 0;
}

static void test_settings(void)
{
    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    assert(menu.page == PAGE_SETTINGS && menu.rows == 5 + AUTO_ROWS + APPROX_ROWS && item() == ITEM_FRAME_RATE);
    assert(text_at(MENU_TEXT_X, MENU_TITLE_Y + 16, "Settings", P4_UI_COLOR_DIM));
    assert(text_at(MENU_TEXT_X, MENU_LIST_Y, "Frame Rate", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_WIDE_RIGHT - 8 * 7, MENU_LIST_Y, "< Game >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_DOWN);
    assert(item() == ITEM_VOLUME);
    assert(text_at(MENU_WIDE_RIGHT - 9 * 7, MENU_LIST_Y + 16, "< -6 dB >",
            P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    press(PCSX_SERIAL_RIGHT);
    press(PCSX_SERIAL_RIGHT);
    assert(volume == 0 && text_at(MENU_WIDE_RIGHT - 8 * 7, MENU_LIST_Y + 16, "< 0 dB >",
            P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_LEFT);
    assert(volume == -3);
    p4_menu_status();
    assert(!strcmp(last_log, "Menu open, page=Settings item=Volume slot=2"));
    /* Back returns to the row that opened the page. */
    press(PCSX_SERIAL_B);
    assert(menu.open && menu.page == PAGE_MAIN && item() == ITEM_SETTINGS);
    /* Home closes from any page. */
    press(PCSX_SERIAL_A);
    assert(menu.page == PAGE_SETTINGS && p4_menu_toggle(0) && !menu.open && running);
}

static int board_rate(unsigned *threshold, uint32_t *changes)
{
    return pcsx_board_frame_rate(threshold, changes);
}

static void test_frame_rate(void)
{
    unsigned threshold;
    uint32_t changes, before;

    /* Game at first. */
    p4_menu_init();
    assert(board_rate(&threshold, &before) == 0 && threshold == 50);
    p4_menu_upkeep();
    assert(!setting_writes);

    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    assert(item() == ITEM_FRAME_RATE && menu.rows == 5 + AUTO_ROWS + APPROX_ROWS);
    /* Auto shows its threshold. */
    press(PCSX_SERIAL_RIGHT);
    assert(board_rate(&threshold, &changes) == PCSX_FRAME_RATE_AUTO && changes != before);
    assert(menu.rows == 6 + AUTO_ROWS + APPROX_ROWS && menu.items[1] == ITEM_AUTO_THRESHOLD && item() == ITEM_FRAME_RATE);
    assert(text_at(MENU_WIDE_RIGHT - 8 * 7, MENU_LIST_Y, "< Auto >", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_TEXT_X, MENU_LIST_Y + 16, "Auto Threshold", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_WIDE_RIGHT - 7 * 7, MENU_LIST_Y + 16, "< 50% >", P4_UI_COLOR_TEXT));
    /* Threshold in 10% steps, 10% to 90%; each step is a change for the core. */
    press(PCSX_SERIAL_DOWN);
    board_rate(&threshold, &before);
    press(PCSX_SERIAL_RIGHT);
    assert(board_rate(&threshold, &changes) == PCSX_FRAME_RATE_AUTO && threshold == 60
            && changes != before);
    for (int i = 0; i < 5; i++)
        press(PCSX_SERIAL_RIGHT);
    assert(board_rate(&threshold, NULL) == PCSX_FRAME_RATE_AUTO && threshold == 90);
    for (int i = 0; i < 10; i++)
        press(PCSX_SERIAL_LEFT);
    assert(board_rate(&threshold, NULL) == PCSX_FRAME_RATE_AUTO && threshold == 10);
    press(PCSX_SERIAL_RIGHT);
    press(PCSX_SERIAL_UP);
    press(PCSX_SERIAL_RIGHT);
    assert(board_rate(&threshold, NULL) == 60 && threshold == 20 && menu.rows == 5 + AUTO_ROWS + APPROX_ROWS);
    assert(text_at(MENU_WIDE_RIGHT - 6 * 7, MENU_LIST_Y, "< 60 >", P4_UI_COLOR_TEXT));
    const int remaining[] = {45, 30, 24, 20, PCSX_FRAME_RATE_GAME};
    for (unsigned i = 0; i < sizeof(remaining) / sizeof(remaining[0]); i++)
    {
        press(PCSX_SERIAL_RIGHT);
        assert(board_rate(NULL, NULL) == remaining[i]);
    }
    press(PCSX_SERIAL_LEFT);
    assert(board_rate(NULL, NULL) == 20);
    /* Auto also without a speaker. */
    press(PCSX_SERIAL_RIGHT);
    speaker_on = false;
    press(PCSX_SERIAL_RIGHT);
    assert(board_rate(&threshold, NULL) == PCSX_FRAME_RATE_AUTO);
    speaker_on = true;
    /* Auto stays Auto with the speaker gone or turned off, with no change
       for the core: the frontend reads frame lateness then. */
    assert(board_rate(&threshold, &before) == PCSX_FRAME_RATE_AUTO);
    speaker_on = false;
    assert(board_rate(&threshold, &changes) == PCSX_FRAME_RATE_AUTO && changes == before);
    speaker_on = true;
    speaker_plays = false;
    assert(board_rate(&threshold, &changes) == PCSX_FRAME_RATE_AUTO && changes == before);
    speaker_plays = true;
    press(PCSX_SERIAL_B);
    p4_menu_close();

    /* Saved between frames outside measured ranges, once */
    quiet = true;
    p4_menu_upkeep();
    assert(!setting_writes);
    quiet = false;
    unsigned disturbs0 = disturbs;
    p4_menu_upkeep();
    assert(setting_writes == 2 && !strcmp(setting_rate, "auto")
            && !strcmp(setting_threshold, "20") && disturbs == disturbs0 + 1);
    p4_menu_upkeep();
    assert(setting_writes == 2);
    assert(!strcmp(last_log, "Setting frame_rate_threshold=20 saved in 0 ms"));

    /* Each new key takes precedence over its old counterpart. */
    static const struct
    {
        const char *rate, *threshold, *old_rate, *old_threshold;
        int selected;
        unsigned auto_level, writes;
        const char *saved_rate, *saved_threshold;
    } boot[] = {
        {"", "", "", "", 0, 50, 0, "", ""},
        {"", "", "off", "90", 0, 90, 2, "game", "90"},
        {"", "", "auto", "20", -1, 20, 2, "auto", "20"},
        {"", "", "1", "35", 30, 30, 2, "30", "30"},
        {"", "", "2", "10", 20, 10, 2, "20", "10"},
        {"", "70", "9", "30", 20, 70, 1, "20", "70"},
        {"30", "", "9", "20", 30, 20, 1, "30", "20"},
        {"24", "60", "9", "10", 24, 60, 0, "24", "60"},
        {"broken-rate", "95", "9", "10", 0, 50, 0, "broken-rate", "95"},
        {"", "", "10", "bad", 0, 50, 2, "game", "50"},
    };
    for (unsigned i = 0; i < sizeof(boot) / sizeof(boot[0]); i++)
    {
        strcpy(setting_rate, boot[i].rate);
        strcpy(setting_threshold, boot[i].threshold);
        strcpy(legacy_rate, boot[i].old_rate);
        strcpy(legacy_threshold, boot[i].old_threshold);
        setting_writes = 0;
        p4_menu_init();
        assert(board_rate(&threshold, NULL) == boot[i].selected && threshold == boot[i].auto_level);
        quiet = true;
        p4_menu_upkeep();
        assert(!setting_writes);
        quiet = false;
        p4_menu_upkeep();
        assert(setting_writes == boot[i].writes && !strcmp(setting_rate, boot[i].saved_rate)
                && !strcmp(setting_threshold, boot[i].saved_threshold));
        p4_menu_upkeep();
        assert(setting_writes == boot[i].writes);
        if (boot[i].writes)
        {
            /* The next boot uses the migrated keys. */
            strcpy(legacy_rate, "auto");
            strcpy(legacy_threshold, "40");
            p4_menu_init();
            assert(board_rate(&threshold, NULL) == boot[i].selected && threshold == boot[i].auto_level);
            p4_menu_upkeep();
            assert(setting_writes == boot[i].writes);
        }
    }
    assert(p4_menu_set_frame_rate("45") && board_rate(NULL, NULL) == 45);
    assert(p4_menu_set_frame_rate_threshold(70));
    assert(!p4_menu_set_frame_rate_threshold(71) && !p4_menu_set_frame_rate("off"));
    assert(board_rate(&threshold, NULL) == 45 && threshold == 70);
    strcpy(setting_rate, "game");
    strcpy(setting_threshold, "50");
    legacy_rate[0] = legacy_threshold[0] = '\0';
    p4_menu_init();
    setting_writes = 0;
}

/* Mute: below Volume, shown with a speaker; A, Left and Right toggle it and
   leave the volume as it is. */
static void test_mute(void)
{
    int before = volume;

    mute_on = false;
    mute_sets = 0;
    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    go_to(ITEM_MUTE);
    assert(menu.items[1] == ITEM_VOLUME && menu.items[2] == ITEM_MUTE && item() == ITEM_MUTE);
    int y = MENU_LIST_Y + 2 * 16;
    assert(text_at(MENU_TEXT_X, y, "Mute", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_WIDE_RIGHT - 7 * 7, y, "< Off >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_A);
    assert(mute_on && mute_sets == 1 && menu.open && item() == ITEM_MUTE);
    assert(text_at(MENU_WIDE_RIGHT - 6 * 7, y, "< On >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(!mute_on);
    press(PCSX_SERIAL_LEFT);
    assert(mute_on && mute_sets == 3 && volume == before);
    p4_menu_status();
    assert(!strcmp(last_log, "Menu open, page=Settings item=Mute slot=2"));
    press(PCSX_SERIAL_B);
    p4_menu_close();
    /* Without a speaker there is no Mute. */
    speaker_on = false;
    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    for (int i = 0; i < menu.rows; i++)
        assert(menu.items[i] != ITEM_MUTE && menu.items[i] != ITEM_VOLUME);
    press(PCSX_SERIAL_B);
    p4_menu_close();
    speaker_on = true;
    mute_on = false;
}

static void test_stalls(void)
{
    /* On at first; nothing to save */
    setting_writes = 0;
    setting_stalls[0] = '\0';
    p4_menu_init();
    assert(pcsx_board_stalls());
    p4_menu_upkeep();
    assert(!setting_writes);

    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    go_to(ITEM_STALLS);
    assert(menu.items[menu.rows - 2 - AUTO_ROWS - APPROX_ROWS] == ITEM_STALLS);
    int y = MENU_LIST_Y + (menu.cursor - menu.top) * 16;
    assert(text_at(MENU_TEXT_X, y, "CPU Stalls", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_WIDE_RIGHT - 6 * 7, y, "< On >", P4_UI_COLOR_TEXT));
    /* Left and Right both toggle. */
    press(PCSX_SERIAL_RIGHT);
    assert(!pcsx_board_stalls());
    assert(text_at(MENU_WIDE_RIGHT - 7 * 7, y, "< Off >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_LEFT);
    assert(pcsx_board_stalls());
    press(PCSX_SERIAL_LEFT);
    assert(!pcsx_board_stalls());
    p4_menu_status();
    assert(!strcmp(last_log, "Menu open, page=Settings item=CPU Stalls slot=2"));
    press(PCSX_SERIAL_B);
    p4_menu_close();

    /* Saved between frames outside measured ranges, once */
    quiet = true;
    p4_menu_upkeep();
    assert(!setting_writes);
    quiet = false;
    p4_menu_upkeep();
    assert(setting_writes == 1 && !strcmp(setting_stalls, "off"));
    assert(!strcmp(last_log, "Setting stalls=off saved in 0 ms"));
    p4_menu_upkeep();
    assert(setting_writes == 1);

    /* Read back at boot; anything but off means on. */
    static const struct
    {
        const char *text;
        bool on;
    } boot[] = {{"off", false}, {"on", true}, {"", true}, {"Off", true}, {"offx", true}};
    for (unsigned i = 0; i < sizeof(boot) / sizeof(boot[0]); i++)
    {
        snprintf(setting_stalls, sizeof(setting_stalls), "%s", boot[i].text);
        p4_menu_init();
        assert(pcsx_board_stalls() == boot[i].on);
    }
    /* What was read counts as saved. */
    setting_writes = 0;
    p4_menu_upkeep();
    assert(!setting_writes);
    setting_stalls[0] = '\0';
    p4_menu_init();
}

#if CONFIG_PCSX_GPU_APPROX
/* GPU Approx: Off, Auto, Auto+, Full, Flat, Auto+ Flat and Full Flat in
   turn, saved by key, Off when the saved key is unknown */
static void test_approx(void)
{
    setting_writes = 0;
    setting_approx[0] = '\0';
    p4_menu_init();
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_OFF);
    p4_menu_upkeep();
    assert(!setting_writes);

    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    go_to(ITEM_APPROX);
    assert(menu.items[menu.rows - APPROX_ROWS - AUTO_ROWS] == ITEM_APPROX);
    assert(menu.items[menu.rows - 1 - AUTO_ROWS] == ITEM_FLAT_DIFF);
    int y = MENU_LIST_Y + (menu.cursor - menu.top) * 16;
    assert(text_at(MENU_TEXT_X, y, "GPU Approx", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_WIDE_RIGHT - 7 * 7, y, "< Off >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_AUTO);
    assert(text_at(MENU_WIDE_RIGHT - 8 * 7, y, "< Auto >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_AUTO_PLUS);
    assert(text_at(MENU_WIDE_RIGHT - 9 * 7, y, "< Auto+ >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_FULL);
    assert(text_at(MENU_WIDE_RIGHT - 8 * 7, y, "< Full >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_FLAT);
    assert(text_at(MENU_WIDE_RIGHT - 8 * 7, y, "< Flat >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_AUTO_PLUS_FLAT);
    assert(text_at(MENU_WIDE_RIGHT - 14 * 7, y, "< Auto+ Flat >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_FULL_FLAT);
    assert(text_at(MENU_WIDE_RIGHT - 13 * 7, y, "< Full Flat >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_OFF);
    press(PCSX_SERIAL_LEFT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_FULL_FLAT);
    press(PCSX_SERIAL_LEFT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_AUTO_PLUS_FLAT);
    press(PCSX_SERIAL_LEFT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_FLAT);
    press(PCSX_SERIAL_LEFT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_FULL);
    press(PCSX_SERIAL_LEFT);
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_AUTO_PLUS);
    press(PCSX_SERIAL_B);
    p4_menu_close();

    /* Saved between frames, once; a failed write waits for the forced save
       before a restart */
    setting_fails = true;
    p4_menu_upkeep();
    assert(!setting_writes);
    setting_fails = false;
    p4_menu_upkeep();
    assert(!setting_writes);
    assert(p4_menu_settings_save());
    assert(setting_writes == 1 && !strcmp(setting_approx, "auto+"));
    p4_menu_upkeep();
    assert(setting_writes == 1);

    /* Read back at boot, with a log line; an unknown key gives Off */
    static const struct
    {
        const char *text;
        enum pcsx_gpu_approx mode;
    } boot[] = {{"full", PCSX_GPU_APPROX_FULL}, {"auto", PCSX_GPU_APPROX_AUTO},
            {"auto+", PCSX_GPU_APPROX_AUTO_PLUS}, {"off", PCSX_GPU_APPROX_OFF},
            {"flat", PCSX_GPU_APPROX_FLAT}, {"auto+flat", PCSX_GPU_APPROX_AUTO_PLUS_FLAT},
            {"full+flat", PCSX_GPU_APPROX_FULL_FLAT}, {"flat+full", PCSX_GPU_APPROX_OFF},
            {"Full", PCSX_GPU_APPROX_OFF}, {"auto +", PCSX_GPU_APPROX_OFF},
            {"", PCSX_GPU_APPROX_OFF}};
    for (unsigned i = 0; i < sizeof(boot) / sizeof(boot[0]); i++)
    {
        snprintf(setting_approx, sizeof(setting_approx), "%s", boot[i].text);
        approx_mode = PCSX_GPU_APPROX_FULL;
        p4_menu_init();
        assert(pcsx_control_gpu_approx() == boot[i].mode);
    }
    setting_writes = 0;
    p4_menu_upkeep();
    assert(!setting_writes);
    setting_approx[0] = '\0';
    p4_menu_init();
}

/* Flat Max Diff: dim with "(Flat only)" outside the Flat modes, steps 8,
   16, 24, 32, 48 and 64 staying at the ends, the console's values moved to
   the next step, saved as a number, read back at boot when 0..255 */
static void test_flat_diff(void)
{
    setting_flat_diff[0] = '\0';
    setting_approx[0] = '\0';
    flat_diff = 16;
    p4_menu_init();
    assert(pcsx_control_gpu_approx_flat() == 16);

    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    go_to(ITEM_FLAT_DIFF);
    int y = MENU_LIST_Y + (menu.cursor - menu.top) * 16;
    assert(text_at(MENU_TEXT_X, y, "Flat Max Diff", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_WIDE_RIGHT - 18 * 7, y, "< 16 > (Flat only)", P4_UI_COLOR_DIM));
    press(PCSX_SERIAL_RIGHT);
    assert(flat_diff == 24);
    approx_mode = PCSX_GPU_APPROX_FLAT;
    press(PCSX_SERIAL_RIGHT);
    assert(flat_diff == 32);
    assert(text_at(MENU_WIDE_RIGHT - 6 * 7, y, "< 32 >", P4_UI_COLOR_TEXT));
    static const int up[] = {48, 64, 64};
    for (unsigned i = 0; i < sizeof(up) / sizeof(up[0]); i++)
    {
        press(PCSX_SERIAL_RIGHT);
        assert(flat_diff == up[i]);
    }
    static const int down[] = {48, 32, 24, 16, 8, 8};
    for (unsigned i = 0; i < sizeof(down) / sizeof(down[0]); i++)
    {
        press(PCSX_SERIAL_LEFT);
        assert(flat_diff == down[i]);
    }
    pcsx_control_set_gpu_approx_flat(20);
    press(PCSX_SERIAL_RIGHT);
    assert(flat_diff == 24);
    pcsx_control_set_gpu_approx_flat(20);
    press(PCSX_SERIAL_LEFT);
    assert(flat_diff == 16);
    pcsx_control_set_gpu_approx_flat(200);
    press(PCSX_SERIAL_LEFT);
    assert(flat_diff == 64);
    press(PCSX_SERIAL_B);
    p4_menu_close();

    setting_writes = 0;
    assert(p4_menu_settings_save());
    assert(setting_writes == 2 && !strcmp(setting_flat_diff, "64") && !strcmp(setting_approx, "flat"));
    p4_menu_upkeep();
    assert(setting_writes == 2);

    static const struct
    {
        const char *text;
        int diff;
    } boot[] = {{"24", 24}, {"0", 0}, {"255", 255}, {"256", 7}, {"-1", 7}, {"12x", 7}, {"", 7}};
    for (unsigned i = 0; i < sizeof(boot) / sizeof(boot[0]); i++)
    {
        snprintf(setting_flat_diff, sizeof(setting_flat_diff), "%s", boot[i].text);
        flat_diff = 7;
        setting_writes = 0;
        p4_menu_init();
        assert(pcsx_control_gpu_approx_flat() == boot[i].diff);
        p4_menu_upkeep();
        assert(!setting_writes);
    }
    setting_flat_diff[0] = '\0';
    setting_approx[0] = '\0';
    flat_diff = 16;
    approx_mode = PCSX_GPU_APPROX_OFF;
    p4_menu_init();
}
#endif

#if CONFIG_PCSX_GPU_APPROX_DEFAULT_FLAT
/* A board default of Flat: used before a saved choice and for an unknown
   key, not saved by itself; a saved choice is kept */
static void test_approx_default(void)
{
    static const struct
    {
        const char *text;
        enum pcsx_gpu_approx mode;
    } boot[] = {{"", PCSX_GPU_APPROX_FLAT}, {"Full", PCSX_GPU_APPROX_FLAT},
            {"off", PCSX_GPU_APPROX_OFF}, {"full", PCSX_GPU_APPROX_FULL}, {"flat", PCSX_GPU_APPROX_FLAT}};
    for (unsigned i = 0; i < sizeof(boot) / sizeof(boot[0]); i++)
    {
        snprintf(setting_approx, sizeof(setting_approx), "%s", boot[i].text);
        approx_mode = PCSX_GPU_APPROX_FULL;
        setting_writes = 0;
        p4_menu_init();
        assert(pcsx_control_gpu_approx() == boot[i].mode);
        p4_menu_upkeep();
        assert(!setting_writes);
    }
    /* a choice of Off is saved as "off" and then kept */
    setting_approx[0] = '\0';
    p4_menu_init();
    pcsx_control_set_gpu_approx(PCSX_GPU_APPROX_OFF);
    assert(p4_menu_settings_save());
    assert(!strcmp(setting_approx, "off"));
    p4_menu_init();
    assert(pcsx_control_gpu_approx() == PCSX_GPU_APPROX_OFF);
    setting_approx[0] = '\0';
    p4_menu_init();
}
#endif

/* Interlace: the board's modes in turn from its default, saved by key;
   a saved mode the board does not show gives the default. */
static void test_interlace(void)
{
    setting_writes = 0;
    setting_interlace[0] = '\0';
    p4_menu_init();
    assert(pcsx_board_interlace() == PCSX_INTERLACE_DISCARD);
    p4_menu_upkeep();
    assert(!setting_writes);

    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    go_to(ITEM_INTERLACE);
    assert(menu.items[menu.rows - 1 - AUTO_ROWS - APPROX_ROWS] == ITEM_INTERLACE);
    int y = MENU_LIST_Y + (menu.cursor - menu.top) * 16;
    assert(text_at(MENU_TEXT_X, y, "Interlace", P4_UI_COLOR_TEXT));
    assert(text_at(MENU_WIDE_RIGHT - 11 * 7, y, "< Discard >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(pcsx_board_interlace() == PCSX_INTERLACE_BOB);
    assert(text_at(MENU_WIDE_RIGHT - 7 * 7, y, "< Bob >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(pcsx_board_interlace() == PCSX_INTERLACE_DISCARD);
    press(PCSX_SERIAL_LEFT);
    assert(pcsx_board_interlace() == PCSX_INTERLACE_BOB);
    press(PCSX_SERIAL_B);
    p4_menu_close();
    p4_menu_upkeep();
    assert(setting_writes == 1 && !strcmp(setting_interlace, "bob"));
    p4_menu_upkeep();
    assert(setting_writes == 1);

    /* All four on a 480-line panel, in order both ways */
    interlace_modes = (1u << PCSX_INTERLACE_MODES) - 1;
    panel_rows = 480;
    static const char *const keys[] = {"progressive", "discard", "bob", "weave"};
    for (int i = 0; i < PCSX_INTERLACE_MODES; i++)
    {
        snprintf(setting_interlace, sizeof(setting_interlace), "%s", keys[i]);
        p4_menu_init();
        assert(pcsx_board_interlace() == (enum pcsx_interlace)i);
    }
    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    go_to(ITEM_INTERLACE);
    press(PCSX_SERIAL_RIGHT);
    assert(pcsx_board_interlace() == PCSX_INTERLACE_PROGRESSIVE);
    press(PCSX_SERIAL_LEFT);
    press(PCSX_SERIAL_LEFT);
    assert(pcsx_board_interlace() == PCSX_INTERLACE_BOB);
    press(PCSX_SERIAL_B);
    p4_menu_close();

    /* Unknown or not shown here: the default */
    snprintf(setting_interlace, sizeof(setting_interlace), "Bob");
    p4_menu_init();
    assert(pcsx_board_interlace() == PCSX_INTERLACE_BOB);
    interlace_modes = 1u << PCSX_INTERLACE_DISCARD | 1u << PCSX_INTERLACE_BOB;
    panel_rows = 240;
    snprintf(setting_interlace, sizeof(setting_interlace), "weave");
    p4_menu_init();
    assert(pcsx_board_interlace() == PCSX_INTERLACE_DISCARD);

    /* Without a saved mode: Discard below 480 panel rows, Bob from 480 */
    static const struct { unsigned rows; enum pcsx_interlace mode; } rules[] = {
        {240, PCSX_INTERLACE_DISCARD}, {272, PCSX_INTERLACE_DISCARD},
        {320, PCSX_INTERLACE_DISCARD}, {479, PCSX_INTERLACE_DISCARD},
        {480, PCSX_INTERLACE_BOB}, {600, PCSX_INTERLACE_BOB}, {800, PCSX_INTERLACE_BOB},
        {1080, PCSX_INTERLACE_BOB},
    };
    interlace_modes = (1u << PCSX_INTERLACE_MODES) - 1;
    setting_interlace[0] = '\0';
    for (unsigned i = 0; i < sizeof(rules) / sizeof(rules[0]); i++)
    {
        panel_rows = rules[i].rows;
        assert(pcsx_interlace_default(rules[i].rows) == rules[i].mode);
        p4_menu_init();
        assert(pcsx_board_interlace() == rules[i].mode);
    }
    interlace_modes = 1u << PCSX_INTERLACE_DISCARD | 1u << PCSX_INTERLACE_BOB;
    panel_rows = 240;
    setting_interlace[0] = '\0';
    p4_menu_init();
    setting_writes = 0;
}

static void test_game_list(void)
{
    folder_count = 10;
    open();
    go_to(ITEM_GAME_LIST);
    press(PCSX_SERIAL_A);
    /* The cursor starts on this boot's game, which is marked. */
    assert(menu.page == PAGE_GAMES && menu.rows == 10 && menu.cursor == 1 && !menu.top);
    assert(text_at(MENU_TEXT_X, MENU_TITLE_Y, "Game List (10)", P4_UI_COLOR_TITLE));
    assert(text_at(MENU_TEXT_X, MENU_GAMES_Y + 16, "*", P4_UI_COLOR_TITLE));
    assert(text_at(MENU_TEXT_X, MENU_FOOTER_Y, "A: Play  B: Back", P4_UI_COLOR_DIM));
    /* The whole name of the cursor game under the box right of the list */
    const int name_y = MENU_GAMES_Y - 2 + MENU_BOX_H + 4;
    assert(text_at(MENU_BOX_X, name_y, "Mr. Driller (USA)", P4_UI_COLOR_TEXT));
    assert(line_has(MENU_GAMES_Y - 2 + (MENU_BOX_H - 13) / 2, MENU_BOX_X, MENU_BOX_X + 120,
            P4_UI_COLOR_DIM));
    p4_menu_status();
    assert(!strcmp(last_log, "Menu open, page=Game List item=Mr. Driller (USA) slot=2"));
    int rows = MENU_ROWS(MENU_GAMES_Y);
    assert(rows == 9);
    /* Up and Down move; Right and Left turn a page; the list scrolls. */
    press(PCSX_SERIAL_UP);
    assert(menu.cursor == 0);
    /* A long name wraps at spaces. */
    static const char *const lines[] = {"Gran Turismo 2 -", "Arcade Mode", "[NTSC-U]",
        "[SCUS-94455]"};
    for (int i = 0; i < 4; i++)
        assert(text_at(MENU_BOX_X, name_y + 16 * i, lines[i], P4_UI_COLOR_TEXT));
    /* The list and the right column do not meet: list names end at
       MENU_LIST_RIGHT, the box holds no name, and the name starts below it. */
    assert(line_has(MENU_GAMES_Y, MENU_LIST_RIGHT - 7, MENU_LIST_RIGHT, P4_UI_COLOR_TEXT));
    for (int y = MENU_GAMES_Y - 3; y < name_y; y++)
        for (int x = MENU_LIST_RIGHT; x < MENU_BOX_X + MENU_BOX_W + 1; x++)
            assert(pixel(x, y) != P4_UI_COLOR_TEXT);
    for (int x = MENU_BOX_X - 1; x < MENU_BOX_X + MENU_BOX_W + 1; x++)
        assert(pixel(x, MENU_GAMES_Y - 3) == P4_UI_COLOR_BORDER
                && pixel(x, MENU_GAMES_Y - 2 + MENU_BOX_H) == P4_UI_COLOR_BORDER);
    press(PCSX_SERIAL_RIGHT);
    assert(menu.cursor == 9 && menu.top == 1);
    assert(text_at(MENU_LIST_RIGHT + 1, MENU_GAMES_Y, "^", P4_UI_COLOR_DIM));
    press(PCSX_SERIAL_RIGHT);
    assert(menu.cursor == 9);
    press(PCSX_SERIAL_LEFT);
    assert(menu.cursor == 0 && menu.top == 0);
    assert(text_at(MENU_LIST_RIGHT + 1, MENU_GAMES_Y + 8 * 16, "v", P4_UI_COLOR_DIM));
    /* A long cursor name scrolls after a second, one pixel per 30 ms. */
    unsigned presents0 = presents;
    now_us += 999999;
    p4_menu_tick();
    assert(presents == presents0 && !menu.marquee.offset);
    now_us += 1;
    p4_menu_tick();
    assert(presents == presents0 + 1 && menu.marquee.offset == 1);
    now_us += 30000;
    p4_menu_tick();
    assert(menu.marquee.offset == 2);
    /* A moves to the game for every boot, with the game held for its card
       and auto state; the board restarts. A busy hold changes nothing. */
    hold_busy = true;
    press(PCSX_SERIAL_A);
    assert(!started[0] && !strcmp(menu.message, "Busy"));
    hold_busy = false;
    unsigned holds0 = holds;
    press(PCSX_SERIAL_A);
    assert(!strcmp(started, "keep Gran Turismo 2 - Arcade Mode [NTSC-U] [SCUS-94455]"));
    assert(!strcmp(menu.message, "Cannot start this game") && holds == holds0 + 1 && !game_held);
    /* An auto save failure is shown before the restart. */
    auto_save_fails = true;
    unsigned presents1 = presents;
    press(PCSX_SERIAL_A);
    assert(presents > presents1 + 1 && !game_held);
    auto_save_fails = false;
    press(PCSX_SERIAL_B);
    assert(menu.page == PAGE_MAIN && item() == ITEM_GAME_LIST);
    p4_menu_close();
    folder_count = 3;

    /* The current game far down the list starts half a page from the top. */
    strcpy(game_path, "/sdcard/roms/Hogs/Hogs.cue");
    folder_count = 10;
    open();
    assert(menu.game_current == 9);
    go_to(ITEM_GAME_LIST);
    press(PCSX_SERIAL_A);
    assert(menu.cursor == 9 && menu.top == 1);
    p4_menu_close();
    /* A game outside a folder has no mark. */
    strcpy(game_path, "/sdcard/roms/Loose.cue");
    open();
    assert(menu.game_current == -1 && !strcmp(menu.name, "Loose"));
    p4_menu_close();
    strcpy(game_path, "");
    open();
    assert(!strcmp(menu.name, "No game loaded"));
    p4_menu_close();
    strcpy(game_path, "/sdcard/roms/Mr. Driller (USA)/Mr. Driller (USA).cue");
    folder_count = 3;
}

static void test_select_start(void)
{
    /* Both in one message while the game runs: the menu opens and the game
       gets no buttons. */
    running = true;
    assert(!p4_menu_input(PCSX_SERIAL_SELECT));
    assert(p4_menu_input(PCSX_SERIAL_SELECT | PCSX_SERIAL_START) && menu.open);
    /* Held keys are not presses inside the menu. */
    assert(p4_menu_input(PCSX_SERIAL_SELECT | PCSX_SERIAL_START) && menu.open);
    assert(p4_menu_input(PCSX_SERIAL_SELECT | PCSX_SERIAL_START | PCSX_SERIAL_B));
    assert(!menu.open && running);
    /* Still held after closing: no new opening until they are released */
    assert(!p4_menu_input(PCSX_SERIAL_SELECT | PCSX_SERIAL_START) && !menu.open);
    assert(!p4_menu_input(0));
    /* Not while the game is stopped, nor during a measured range */
    running = false;
    assert(!p4_menu_input(PCSX_SERIAL_SELECT | PCSX_SERIAL_START) && !menu.open);
    assert(!p4_menu_input(0));
    running = true;
    quiet = true;
    assert(!p4_menu_input(PCSX_SERIAL_SELECT | PCSX_SERIAL_START) && !menu.open);
    assert(!p4_menu_toggle(0) && running);
    quiet = false;
    assert(!p4_menu_input(0));
    /* Other buttons go to the game while closed. */
    assert(!p4_menu_input(PCSX_SERIAL_A | PCSX_SERIAL_START));
    assert(!p4_menu_input(0));
    /* Without a mounted card neither home nor Select+Start opens it, and
       the card is not read. */
    card_ready = false;
    unsigned reads = folder_reads, stops0 = stops;
    assert(!p4_menu_toggle(0) && !menu.open);
    assert(!p4_menu_input(PCSX_SERIAL_SELECT | PCSX_SERIAL_START) && !menu.open);
    assert(!p4_menu_input(0));
    assert(folder_reads == reads && stops == stops0 && running);
    card_ready = true;
}

static void test_capture_and_memory(void)
{
    /* Without a picture of the game the backdrop is black. */
    capture_fails = true;
    open();
    assert(pixel(5, 5) == 0);
    p4_menu_close();
    capture_fails = false;
    /* Memory is kept from the first opening. */
    uint16_t *picture = menu.picture;
    open();
    assert(menu.picture == picture);
    p4_menu_close();
}

static void test_no_memory(void)
{
    /* Run first: nothing is allocated yet. */
    no_memory = true;
    running = true;
    assert(!p4_menu_toggle(0) && running && !menu.open && !opens);
    assert(!strcmp(last_log, "Menu unavailable: no memory"));
    no_memory = false;
}

/* At 400 x 240 (an 800 x 480 panel) the menu is the 320 x 240 one moved
   40 pixels right: the slot box on the main page and the game list with
   its box. */
static void test_wide_ui(void)
{
    static uint16_t small[320 * 240], wide[400 * 240];
    uint16_t *saved;

    folder_count = 10;
    open();
    for (int page = 0; page < 2; page++) {
        if (page)
        {
            go_to(ITEM_GAME_LIST);
            press(PCSX_SERIAL_A);
            assert(menu.page == PAGE_GAMES);
        }
        else
            go_to(ITEM_SLOT);
        compose(small);
        saved = menu.saved;
        menu.saved = malloc(sizeof(wide));
        assert(menu.saved);
        for (unsigned i = 0; i < 400 * 240; i++)
            menu.saved[i] = GAME_COLOR;
        p4_ui_set_size(400, 240);
        assert(P4_UI_PANEL_X == 60 && MENU_LIST_RIGHT == 200 && MENU_BOX_X == 210);
        compose(wide);
        p4_ui_set_size(320, 240);
        free(menu.saved);
        menu.saved = saved;
        for (int y = 0; y < 240; y++)
            for (int x = 0; x < 400; x++)
                assert(wide[y * 400 + x] == (x < 40 || x >= 360 ? small[y * 320]
                        : small[y * 320 + x - 40]));
    }
    p4_menu_close();
}

#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* The layers for the touch pad: the composed picture stays the same, the
   background is the dimmed screen, and the menu layer over it gives the
   picture within 2 steps per channel (halving drops low bits); outside the
   panel it is empty. */
extern uint32_t *mock_menu_layer;
extern uint16_t *mock_menu_background;

static void check_layers(void)
{
    static uint16_t plain[PICTURE_PIXELS], background[PICTURE_PIXELS];
    static uint32_t layer[PICTURE_PIXELS];

    mock_menu_layer = NULL;
    redraw();
    memcpy(plain, shown, sizeof(plain));
    mock_menu_layer = layer;
    mock_menu_background = background;
    redraw();
    mock_menu_layer = NULL;
    assert(!memcmp(plain, shown, sizeof(plain)));
    for (int i = 0; i < PICTURE_PIXELS; i++)
    {
        int x = i % 320, y = i / 320;
        unsigned alpha = layer[i] >> 24;
        assert(background[i] == ((menu.saved[i] >> 1) & 0x7bef));
        assert(alpha == 0 || alpha >= 128);
        if (x < P4_UI_PANEL_X || x >= P4_UI_PANEL_X + P4_UI_PANEL_W
                || y < P4_UI_PANEL_Y || y >= P4_UI_PANEL_Y + P4_UI_PANEL_H)
            assert(!layer[i]);
        else
            assert(alpha);
        for (int shift = 0; shift < 3; shift++)
        {
            static const int bits[3] = {5, 6, 5}, at[3] = {0, 5, 11};
            int max = (1 << bits[shift]) - 1;
            int below = background[i] >> at[shift] & max;
            int want = plain[i] >> at[shift] & max;
            int color = layer[i] >> (8 * shift) & 255;
            int got = (color * (int)alpha * max / 255 + below * 255 * (255 - (int)alpha) / 255
                    + 127) / 255;
            assert(got - want <= 2 && want - got <= 2);
        }
    }
}

static void test_layers(void)
{
    open();
    for (int i = 0; i < PICTURE_PIXELS; i++)
        menu.saved[i] = (uint16_t)(i * 37);
    check_layers();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    check_layers();
    p4_menu_close();
}
#endif

/* menu_wifi_test.c takes the fakes above with its own tests. */
#ifndef MENU_TEST_NO_MAIN
int main(void)
{
    test_no_memory();
    test_open_and_rows();
    test_cursor_and_repeat();
    test_slot_save_load_reset();
    test_state_auto();
    test_settings();
    test_frame_rate();
    test_mute();
    test_stalls();
    test_interlace();
#if CONFIG_PCSX_GPU_APPROX_DEFAULT_FLAT
    test_approx_default();
    (void)test_approx;
    (void)test_flat_diff;
#elif CONFIG_PCSX_GPU_APPROX
    test_approx();
    test_flat_diff();
#endif
    test_game_list();
    test_select_start();
    test_capture_and_memory();
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    test_layers();
#endif
    test_wide_ui();
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    printf("PASS with layers\n");
#else
    printf("PASS\n");
#endif
    return 0;
}
#endif
