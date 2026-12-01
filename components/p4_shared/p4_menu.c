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
#include "pcsx_png.h"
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
#if CONFIG_PCSX_GPU_APPROX
#include "esp_attr.h"
#endif

/* The 480-line mode until a choice is saved, from the panel rows */
static enum pcsx_interlace interlace_default(void)
{
    unsigned width, height;

    pcsx_board_panel(&width, &height);
    return pcsx_interlace_default(height);
}
#if CONFIG_PCSX_P4_WIFI
#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "p4_keyboard.h"
#include "p4_transfer.h"
#include "p4_transfer_ui.h"
#include "p4_wifi.h"
#include "p4_wifi_ui.h"
#endif

#if CONFIG_PCSX_P4_USB_BT
#include "esp_attr.h"
#include "p4_bt.h"
#endif
#if CONFIG_PCSX_STATE_AUTO
#define STATE_AUTO 1
#else
#define STATE_AUTO 0
#endif

/* Automatic states: the settings, changed by the console task and read by
   any task */
static atomic_bool state_auto_save = true, state_auto_load;

static void state_auto_init(void)
{
    char text[8];

    atomic_store(&state_auto_save, !p4_setting_get("state_auto_save", text, sizeof(text))
            || strcmp(text, "off"));
    atomic_store(&state_auto_load, p4_setting_get("state_auto_load", text, sizeof(text))
            && !strcmp(text, "on"));
}

void pcsx_board_state_auto(bool *save, bool *load)
{
    *save = STATE_AUTO && atomic_load(&state_auto_save);
    *load = STATE_AUTO && atomic_load(&state_auto_load);
}

#if CONFIG_PCSX_GPU_APPROX
static const char *const approx_keys[PCSX_GPU_APPROX_MODES] = {"off", "auto", "auto+", "full",
    "flat", "auto+flat", "full+flat"};

/* The board's mode before a saved choice (Kconfig choice GPU Approx before a
   saved choice) */
static int approx_default(void)
{
#if CONFIG_PCSX_GPU_APPROX_DEFAULT_AUTO
    return PCSX_GPU_APPROX_AUTO;
#elif CONFIG_PCSX_GPU_APPROX_DEFAULT_AUTO_PLUS
    return PCSX_GPU_APPROX_AUTO_PLUS;
#elif CONFIG_PCSX_GPU_APPROX_DEFAULT_FULL
    return PCSX_GPU_APPROX_FULL;
#elif CONFIG_PCSX_GPU_APPROX_DEFAULT_FLAT
    return PCSX_GPU_APPROX_FLAT;
#elif CONFIG_PCSX_GPU_APPROX_DEFAULT_AUTO_PLUS_FLAT
    return PCSX_GPU_APPROX_AUTO_PLUS_FLAT;
#elif CONFIG_PCSX_GPU_APPROX_DEFAULT_FULL_FLAT
    return PCSX_GPU_APPROX_FULL_FLAT;
#else
    return PCSX_GPU_APPROX_OFF;
#endif
}

/* Flat Max Diff as in the settings file; frontend task only, in PSRAM */
static EXT_RAM_BSS_ATTR int flat_diff_saved;

/* At boot, with or without the menu: the saved mode, else the board's, and
   the saved Flat Max Diff (0..255), else the board's */
static int approx_init(void)
{
    int mode = approx_default();
    char key[12];

    if (p4_setting_get("gpu_approx", key, sizeof(key)))
        for (int i = 0; i < PCSX_GPU_APPROX_MODES; i++)
            if (!strcmp(key, approx_keys[i]))
                mode = i;
    if (p4_setting_get("gpu_flat_diff", key, sizeof(key)))
    {
        char *end;
        long diff = strtol(key, &end, 10);
        if (end != key && !*end && diff >= 0 && diff <= 255)
            pcsx_control_set_gpu_approx_flat((int)diff);
    }
    flat_diff_saved = pcsx_control_gpu_approx_flat();
    pcsx_control_set_gpu_approx((enum pcsx_gpu_approx)mode);
    ESP_LOGI("p4_nano", "GPU approx: %s, flat max diff %d", approx_keys[mode], flat_diff_saved);
    return mode;
}
#endif

static const struct
{
    int rate;
    const char *key, *label;
} frame_rates[] = {
    {PCSX_FRAME_RATE_GAME, "game", "Game"},
    {PCSX_FRAME_RATE_AUTO, "auto", "Auto"},
    {60, "60", "60"},
    {45, "45", "45"},
    {30, "30", "30"},
    {24, "24", "24"},
    {20, "20", "20"},
};

#define FRAME_RATES (sizeof(frame_rates) / sizeof(frame_rates[0]))

static unsigned frame_rate_index(int rate)
{
    for (unsigned i = 0; i < FRAME_RATES; i++)
        if (frame_rates[i].rate == rate)
            return i;
    return 0;
}

const char *p4_menu_frame_rate_name(int rate)
{
    return frame_rates[frame_rate_index(rate)].label;
}

static const char *TAG = "p4_nano";

#define THRESHOLD_MIN 10
#define THRESHOLD_MAX 90
#define THRESHOLD_STEP 10
#define THRESHOLD_DEFAULT 50

/* Frame Rate is changed by the console task and read by the frontend. */
static atomic_int frame_rate;
static atomic_uint frame_rate_threshold = THRESHOLD_DEFAULT;
static atomic_uint frame_rate_changes;
/* As in the settings file; frontend task only */
static int rate_saved;
static unsigned threshold_saved = THRESHOLD_DEFAULT;
static bool migrate_rate, migrate_threshold;

static bool parse_frame_rate(const char *key, int *rate)
{
    for (unsigned i = 0; i < FRAME_RATES; i++)
        if (!strcmp(key, frame_rates[i].key))
        {
            *rate = frame_rates[i].rate;
            return true;
        }
    return false;
}

static void set_frame_rate(int rate)
{
    if (atomic_exchange(&frame_rate, rate) != rate)
        atomic_fetch_add(&frame_rate_changes, 1);
}

static void set_frame_rate_threshold(unsigned threshold)
{
    if (atomic_exchange(&frame_rate_threshold, threshold) != threshold)
        atomic_fetch_add(&frame_rate_changes, 1);
}

static void frame_rate_init(void)
{
    char text[P4_SETTINGS_LINE_BYTES], *end;

    migrate_rate = migrate_threshold = false;
    rate_saved = PCSX_FRAME_RATE_GAME;
    if (p4_setting_get("frame_rate", text, sizeof(text)))
        parse_frame_rate(text, &rate_saved);
    else if (p4_setting_get("frameskip", text, sizeof(text)))
    {
        migrate_rate = true;
        long n = strtol(text, &end, 10);
        if (!strcmp(text, "auto"))
            rate_saved = PCSX_FRAME_RATE_AUTO;
        else if (end != text && !*end && n >= 1 && n <= 9)
            rate_saved = n == 1 ? 30 : 20;
    }
    threshold_saved = THRESHOLD_DEFAULT;
    bool found = p4_setting_get("frame_rate_threshold", text, sizeof(text));
    if (!found)
        found = migrate_threshold = p4_setting_get("frameskip_threshold", text, sizeof(text));
    if (found)
    {
        long n = strtol(text, &end, 10);
        if (end != text && !*end && n >= THRESHOLD_MIN && n <= THRESHOLD_MAX)
            threshold_saved = (unsigned)n / THRESHOLD_STEP * THRESHOLD_STEP;
    }
    set_frame_rate(rate_saved);
    set_frame_rate_threshold(threshold_saved);
}

int pcsx_board_frame_rate(unsigned *threshold, uint32_t *changes)
{
    if (threshold)
        *threshold = atomic_load(&frame_rate_threshold);
    if (changes)
        *changes = atomic_load(&frame_rate_changes);
    return atomic_load(&frame_rate);
}

/* Choices whose last write failed (frontend task, or with the game held):
   not written again between frames until they change, but before a
   restart (force). */
enum
{
    SAVE_FRAME_RATE,
    SAVE_THRESHOLD,
#if CONFIG_PCSX_P4_MENU
    SAVE_STALLS,
    SAVE_INTERLACE,
    SAVE_SLOT,
    SAVE_AUTO_SAVE,
    SAVE_AUTO_LOAD,
    SAVE_PAD,
    SAVE_PAD_OPACITY,
    SAVE_APPROX,
    SAVE_FLAT_DIFF,
#endif
};
static unsigned save_failed;

/* Whether choice k is written: changed, or failed before and forced */
static bool save_due(bool changed, unsigned k, bool force)
{
    return changed || (force && save_failed >> k & 1);
}

/* False when the write failed. */
static bool save(unsigned k, const char *key, const char *value)
{
    int64_t start = esp_timer_get_time();

    if (!p4_setting_set(key, value))
    {
        save_failed |= 1u << k;
        return false;
    }
    save_failed &= ~(1u << k);
    ESP_LOGI(TAG, "Setting %s=%s saved in %u ms", key, value,
            (unsigned)((esp_timer_get_time() - start + 500) / 1000));
    return true;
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
#define MENU_BOX_H 90
#define MENU_BOX_CHARS (MENU_BOX_W / P4_FONT_WIDTH)
#define MENU_NAME_LINES 4
#define MENU_FOOTER_Y (P4_UI_PANEL_Y + P4_UI_PANEL_H - 8 - P4_FONT_HEIGHT)
#define MENU_ROWS(y) ((MENU_FOOTER_Y - 4 - (y)) / P4_UI_LINE)
#define MENU_DIRECTIONS (PCSX_SERIAL_UP | PCSX_SERIAL_DOWN | PCSX_SERIAL_LEFT | PCSX_SERIAL_RIGHT)
#define MENU_OPEN_KEYS (PCSX_SERIAL_SELECT | PCSX_SERIAL_START)
#define MENU_GAMES 128
#define MENU_AUTO_SLOT PCSX_CONTROL_AUTO_SLOT
/* The task that runs the keyboard, the network list and File Transfer */
#define SCREEN_STACK 6144
/* How long a stopped game may take to answer a hold */
#define MENU_HOLD_MS 2000

enum page
{
    PAGE_MAIN,
    PAGE_SETTINGS,
    PAGE_GAMES,
    PAGE_WIFI,
#if CONFIG_PCSX_P4_USB_BT
    PAGE_BT,
#endif
};

enum item
{
    ITEM_RESUME,
    ITEM_SLOT,
    ITEM_SAVE,
    ITEM_LOAD,
    ITEM_RESET,
    ITEM_GAME_LIST,
    ITEM_TRANSFER,
    ITEM_SETTINGS,
    ITEM_FRAME_RATE,
    ITEM_AUTO_THRESHOLD,
    ITEM_VOLUME,
    ITEM_MUTE,
    ITEM_STALLS,
    ITEM_INTERLACE,
#if CONFIG_PCSX_GPU_APPROX
    ITEM_APPROX,
    ITEM_FLAT_DIFF,
#endif
    ITEM_AUTO_SAVE,
    ITEM_AUTO_LOAD,
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    ITEM_VIRTUAL_PAD,
    ITEM_PAD_OPACITY,
#endif
    ITEM_WIFI,
    ITEM_WIFI_NETWORK,
    ITEM_WIFI_PASSWORD,
    ITEM_WIFI_CONNECT,
    ITEM_WIFI_FORGET,
#if CONFIG_PCSX_P4_USB_BT
    ITEM_BT,
    ITEM_BT_STATUS,
    ITEM_BT_SEARCH,
    ITEM_BT_DEVICE,
    ITEM_BT_ADDRESS,
    ITEM_BT_CONNECT,
    ITEM_BT_DISCONNECT,
    ITEM_BT_AUTO,
    ITEM_BT_FORGET,
    ITEM_BT_FORGET_ALL,
#endif
    ITEMS
};

enum pending
{
    PENDING_NONE,
    PENDING_SAVE,
    PENDING_LOAD
};

static const char *const page_names[] = {"Main", "Settings", "Game List", "Settings > Wi-Fi",
#if CONFIG_PCSX_P4_USB_BT
    "Settings > Bluetooth",
#endif
};
static const char *const item_names[ITEMS] = {
    "Resume", "Slot", "Save State", "Load State", "Reset Game", "Game List", "File Transfer",
    "Settings", "Frame Rate", "Auto Threshold", "Volume", "Mute", "CPU Stalls", "Interlace",
#if CONFIG_PCSX_GPU_APPROX
    "GPU Approx", "Flat Max Diff",
#endif
    "Auto Save", "Auto Load",
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    "Virtual Pad", "Pad Opacity",
#endif
    "Wi-Fi", "Network", "Password", "Connect", "Forget",
#if CONFIG_PCSX_P4_USB_BT
    "Bluetooth", "Status", "Search", "Controller", "Address", "Pair / Connect",
    "Disconnect / Cancel", "Auto Reconnect", "Forget Controller", "Forget All",
#endif
};
static const enum page item_pages[ITEMS] = {
    [ITEM_FRAME_RATE] = PAGE_SETTINGS,
    [ITEM_AUTO_THRESHOLD] = PAGE_SETTINGS,
    [ITEM_VOLUME] = PAGE_SETTINGS,
    [ITEM_MUTE] = PAGE_SETTINGS,
    [ITEM_STALLS] = PAGE_SETTINGS,
    [ITEM_INTERLACE] = PAGE_SETTINGS,
#if CONFIG_PCSX_GPU_APPROX
    [ITEM_APPROX] = PAGE_SETTINGS,
    [ITEM_FLAT_DIFF] = PAGE_SETTINGS,
#endif
    [ITEM_AUTO_SAVE] = PAGE_SETTINGS,
    [ITEM_AUTO_LOAD] = PAGE_SETTINGS,
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    [ITEM_VIRTUAL_PAD] = PAGE_SETTINGS,
    [ITEM_PAD_OPACITY] = PAGE_SETTINGS,
#endif
    [ITEM_WIFI] = PAGE_SETTINGS,
    [ITEM_WIFI_NETWORK] = PAGE_WIFI,
    [ITEM_WIFI_PASSWORD] = PAGE_WIFI,
    [ITEM_WIFI_CONNECT] = PAGE_WIFI,
    [ITEM_WIFI_FORGET] = PAGE_WIFI,
#if CONFIG_PCSX_P4_USB_BT
    [ITEM_BT] = PAGE_SETTINGS,
    [ITEM_BT_STATUS] = PAGE_BT,
    [ITEM_BT_SEARCH] = PAGE_BT,
    [ITEM_BT_DEVICE] = PAGE_BT,
    [ITEM_BT_ADDRESS] = PAGE_BT,
    [ITEM_BT_CONNECT] = PAGE_BT,
    [ITEM_BT_DISCONNECT] = PAGE_BT,
    [ITEM_BT_AUTO] = PAGE_BT,
    [ITEM_BT_FORGET] = PAGE_BT,
    [ITEM_BT_FORGET_ALL] = PAGE_BT,
#endif
};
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
#if CONFIG_PCSX_GPU_APPROX
/* As in the settings file; frontend task only, in PSRAM. The mode itself
   is in pcsx_control. */
static EXT_RAM_BSS_ATTR int approx_saved;
static const char *const approx_names[PCSX_GPU_APPROX_MODES] = {"Off", "Auto", "Auto+", "Full",
    "Flat", "Auto+ Flat", "Full Flat"};
/* The menu's Flat Max Diff steps; the console sets any value */
static const int flat_diff_steps[] = {8, 16, 24, 32, 48, 64};

/* The Flat Max Diff step next to diff, up or down (staying at the ends) */
static int flat_diff_step(int diff, bool up)
{
    int n = sizeof(flat_diff_steps) / sizeof(flat_diff_steps[0]);

    if (up)
    {
        for (int i = 0; i < n; i++)
            if (flat_diff_steps[i] > diff)
                return flat_diff_steps[i];
        return flat_diff_steps[n - 1];
    }
    for (int i = n - 1; i >= 0; i--)
        if (flat_diff_steps[i] < diff)
            return flat_diff_steps[i];
    return flat_diff_steps[0];
}

#endif
/* The menu's state slot (0-9 or MENU_AUTO_SLOT), set by the console task
   and read by the frontend task */
static atomic_uint state_slot;
/* As in the settings file; frontend task only */
static unsigned state_slot_saved;
static bool auto_save_saved = true, auto_load_saved;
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
    /* The size of the selected slot's file, or -1, and its picture at 3/4
       (RGB565) when slot_picture is set */
    long slot_size;
    bool slot_picture;
    uint16_t *thumb;
    /* For p4_state_picture(), while open; NULL without memory */
    uint8_t *picture_work;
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

#if CONFIG_PCSX_P4_WIFI
enum screen_state
{
    SCREEN_IDLE,
    SCREEN_RUNNING,
    SCREEN_ENDED
};

/* A screen runs in its own task. From start_screen() until it sets
   SCREEN_ENDED, the task owns the menu, its pictures and the Wi-Fi state;
   the console task then touches only screen.held, home and quit, and the
   button fields of p4_menu_input(). After SCREEN_ENDED the console applies
   how it ended. */
static struct
{
    atomic_int state;
    enum item item;
    enum p4_ui_exit exit;
    /* File Transfer: the game is held, files of it changed, and the card is
       not settled (a cut replace not undone, the server not stopped, or old
       memory card files left); the memory card stored first */
    bool hold, changed, unsettled, card_saved;
    /* Buttons held; home and the console closing the menu */
    atomic_uint held;
    atomic_bool home, quit;
    /* Reads of the input while home waits */
    atomic_uint home_reads;
} screen;
/* The game stays held after a failed restart (its files changed under it)
   or a File Transfer that did not settle the card. */
static bool card_held;

/* Wi-Fi runs only while its page or File Transfer is open. The page edits
   a network and password; the settings get them only once they connect.
   Internal RAM is short: plain Wi-Fi data lives in PSRAM. */
static bool wifi_on;
static EXT_RAM_BSS_ATTR struct p4_settings_wifi wifi, wifi_saved;
static EXT_RAM_BSS_ATTR char wifi_status[24];

/* A connection runs in its own task, so the menu keeps working. */
enum wifi_job
{
    WIFI_IDLE,
    WIFI_BUSY,
    WIFI_DONE,
};

static atomic_int wifi_job;
/* Set when the page closes during a join: the join is dropped. */
static atomic_bool wifi_cancel;
static esp_err_t wifi_result;
static EXT_RAM_BSS_ATTR struct p4_settings_wifi wifi_try;
static EXT_RAM_BSS_ATTR char wifi_psk[65];
static EXT_RAM_BSS_ATTR char wifi_address[16];

static bool screen_running(void)
{
    return atomic_load(&screen.state) != SCREEN_IDLE;
}

static void wifi_connect(void);
static void wifi_close(void);
#endif
#if CONFIG_PCSX_P4_USB_BT
/* Bluetooth page, console task only: the last info read, the chosen pad,
   and the item that waits for a second A (-1: none) until confirm_us. */
static EXT_RAM_BSS_ATTR struct p4_bt_info bt;
static unsigned bt_selected;
static int bt_confirm = -1;
static int64_t bt_poll_us, bt_confirm_us;
#endif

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
    if (item == ITEM_AUTO_THRESHOLD)
        return atomic_load(&frame_rate) == PCSX_FRAME_RATE_AUTO;
    if (item == ITEM_AUTO_SAVE || item == ITEM_AUTO_LOAD)
        return STATE_AUTO;
    if (item == ITEM_VOLUME || item == ITEM_MUTE)
        return speaker();
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    if (item == ITEM_VIRTUAL_PAD || item == ITEM_PAD_OPACITY)
        return p4_board_virtual_pad_available();
#endif
#if !CONFIG_PCSX_P4_WIFI
    if (item == ITEM_TRANSFER || item == ITEM_WIFI)
        return false;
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

#if CONFIG_PCSX_P4_USB_BT
static const char *bt_state_name(enum p4_bt_state state)
{
    static const char *const names[] = {
        "Disabled", "No adapter", "Starting", "Ready", "Searching",
        "Connecting", "Connected", "Disconnecting", "Error",
    };

    return state <= P4_BT_ERROR ? names[state] : "Error";
}

#endif
/* A value shown dim: Flat Max Diff outside the Flat modes */
static bool item_dim(enum item item)
{
#if CONFIG_PCSX_GPU_APPROX
    return item == ITEM_FLAT_DIFF && pcsx_control_gpu_approx() < PCSX_GPU_APPROX_FLAT;
#else
    (void)item;
    return false;
#endif
}

static bool item_value(enum item item, char *value, size_t size)
{
    int db;
    bool muted;

    if (item == ITEM_SLOT && menu.slot == MENU_AUTO_SLOT)
        snprintf(value, size, "< Auto >");
    else if (item == ITEM_SLOT)
        snprintf(value, size, "< %u >", menu.slot);
    else if (item == ITEM_AUTO_SAVE)
        snprintf(value, size, "< %s >", atomic_load(&state_auto_save) ? "On" : "Off");
    else if (item == ITEM_AUTO_LOAD)
        snprintf(value, size, "< %s >", atomic_load(&state_auto_load) ? "On" : "Off");
    else if (item == ITEM_FRAME_RATE)
        snprintf(value, size, "< %s >", p4_menu_frame_rate_name(atomic_load(&frame_rate)));
    else if (item == ITEM_AUTO_THRESHOLD)
        snprintf(value, size, "< %u%% >", atomic_load(&frame_rate_threshold));
    else if (item == ITEM_VOLUME && p4_audio_volume(0, &db))
        snprintf(value, size, "< %d dB >", db);
    else if (item == ITEM_MUTE && p4_audio_mute(-1, &muted))
        snprintf(value, size, "< %s >", muted ? "On" : "Off");
    else if (item == ITEM_STALLS)
        snprintf(value, size, "< %s >", atomic_load(&stalls_on) ? "On" : "Off");
    else if (item == ITEM_INTERLACE)
        snprintf(value, size, "< %s >", interlace_names[pcsx_board_interlace()]);
#if CONFIG_PCSX_GPU_APPROX
    else if (item == ITEM_APPROX)
        snprintf(value, size, "< %s >", approx_names[pcsx_control_gpu_approx()]);
    /* dim, with the note, outside the Flat modes (item_dim()) */
    else if (item == ITEM_FLAT_DIFF)
        snprintf(value, size, pcsx_control_gpu_approx() >= PCSX_GPU_APPROX_FLAT ? "< %d >" :
                "< %d > (Flat only)", pcsx_control_gpu_approx_flat());
#endif
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    else if (item == ITEM_VIRTUAL_PAD)
        snprintf(value, size, p4_board_virtual_pad_enabled() ? "< On >" : "< Off >");
    else if (item == ITEM_PAD_OPACITY)
        snprintf(value, size, "< %u%% >", p4_board_virtual_pad_opacity());
#endif
    else if (item == ITEM_GAME_LIST || item == ITEM_SETTINGS || item == ITEM_WIFI)
        snprintf(value, size, ">");
#if CONFIG_PCSX_P4_USB_BT
    else if (item == ITEM_BT)
        snprintf(value, size, ">");
    else if (item == ITEM_BT_STATUS)
        snprintf(value, size, "%s", bt_state_name(bt.state));
    else if (item == ITEM_BT_SEARCH)
        snprintf(value, size, bt.state == P4_BT_SEARCHING ? "< Stop >" : "< Start >");
    else if (item == ITEM_BT_DEVICE && !bt.count)
        snprintf(value, size, "(none)");
    else if (item == ITEM_BT_DEVICE)
    {
        const struct p4_bt_device *device = &bt.devices[bt_selected];

        snprintf(value, size, "< %u/%u %.10s%s >", bt_selected + 1, bt.count,
                device->pad == P4_BT_PAD_DS5 ? "Sense" : device->pad == P4_BT_PAD_DS4 ? "DS4"
                : device->name[0] ? device->name : "Pad", device->paired ? "*" : "");
    }
    else if (item == ITEM_BT_ADDRESS && bt.count)
    {
        const uint8_t *a = bt.devices[bt_selected].address;

        snprintf(value, size, "%02X:%02X:%02X:%02X:%02X:%02X", a[0], a[1], a[2], a[3], a[4],
                a[5]);
    }
    else if (item == ITEM_BT_AUTO)
        snprintf(value, size, bt.auto_connect ? "< On >" : "< Off >");
#endif
#if CONFIG_PCSX_P4_WIFI
    else if (item == ITEM_WIFI_NETWORK)
        snprintf(value, size, "%s", wifi.ssid[0] ? wifi.ssid : "(none)");
    else if (item == ITEM_WIFI_PASSWORD)
        /* A kept key does not tell the password's length. */
        snprintf(value, size, "%s", wifi.password[0] || wifi.psk[0] ? "********" : "(none)");
    else if (item == ITEM_WIFI_CONNECT && wifi_status[0])
        snprintf(value, size, "%s", wifi_status);
#endif
    else
        return false;
    return true;
}

/* "Auto" or the slot number */
static const char *slot_name(unsigned slot)
{
    static const char *const names[] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "Auto"};

    return names[slot <= MENU_AUTO_SLOT ? slot : MENU_AUTO_SLOT];
}

/* The slot box: the state's picture, or whether the slot holds a state and
   its size */
static void draw_slot(uint16_t *pixels)
{
    const int y0 = MENU_LIST_Y - 2;
    char text[24];

    if (menu.slot_picture)
        p4_ui_image(pixels, MENU_BOX_X, y0, MENU_BOX_W, MENU_BOX_H, menu.thumb);
    else
    {
        p4_ui_fill(pixels, MENU_BOX_X, y0, MENU_BOX_W, MENU_BOX_H, P4_UI_COLOR_EMPTY);
        snprintf(text, sizeof(text), menu.slot_size < 0 ? "Empty" : "No picture");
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
    }
    p4_ui_frame(pixels, MENU_BOX_X - 1, y0 - 1, MENU_BOX_W + 2, MENU_BOX_H + 2,
            P4_UI_COLOR_BORDER);
    snprintf(text, sizeof(text), "Slot %s", slot_name(menu.slot));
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

/* Over the dimmed screen in pixels: with the touch pad, the board's
   background gets it and its layer starts empty; the drawing goes to both
   until layers_end(). */
static void layers_begin(uint16_t *pixels)
{
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    uint16_t *background;
    uint32_t *layer = p4_lcd_menu_layer(&background);
    if (layer)
    {
        memcpy(background, pixels, MENU_BYTES);
        memset(layer, 0, MENU_BYTES * 2);
    }
    p4_ui_set_layer(pixels, layer);
#endif
}

static void layers_end(void)
{
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    p4_ui_set_layer(NULL, NULL);
#endif
}

static void compose(uint16_t *pixels)
{
    const bool games = menu.page == PAGE_GAMES;
    const int right = menu.page == PAGE_SETTINGS || menu.page == PAGE_WIFI
#if CONFIG_PCSX_P4_USB_BT
            || menu.page == PAGE_BT
#endif
            ? MENU_WIDE_RIGHT : MENU_LIST_RIGHT;
    const int y0 = list_y(), rows = MENU_ROWS(y0);
    char text[48];
    int y = MENU_TITLE_Y;

    p4_ui_backdrop(pixels, menu.saved);
    /* The board shows the touch pad between the dimmed screen and the menu. */
    layers_begin(pixels);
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
        const char *name = item_names[menu.items[i]];
        p4_ui_text(pixels, MENU_TEXT_X, y, name, MENU_TEXT_CHARS, P4_UI_COLOR_TEXT);
        if (item_value(menu.items[i], text, sizeof(text)))
        {
            /* A long value ends in "..." before the name. */
            int chars = (right - MENU_TEXT_X) / P4_FONT_WIDTH - (int)strlen(name) - 1;
            int width = p4_ui_text_width(text);
            if (width > chars * P4_FONT_WIDTH)
                width = chars * P4_FONT_WIDTH;
            p4_ui_text(pixels, right - width, y, text, chars,
                    item_dim(menu.items[i]) ? P4_UI_COLOR_DIM : P4_UI_COLOR_TEXT);
        }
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
    layers_end();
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

/* The slot's size and its picture, scaled to 3/4 (each 4 x 4 block of the
   160 x 120 rows gives 3 x 3 pixels) */
static void read_slot(void)
{
    const uint8_t *rows = NULL;

    menu.slot_size = p4_state_size(menu.slot);
    if (menu.slot_size >= 0 && menu.picture_work)
        rows = p4_state_picture(menu.slot, menu.picture_work);
    menu.slot_picture = rows != NULL;
    for (int y = 0; rows && y < MENU_BOX_H; y++)
    {
        const uint8_t *row = rows + y * 4 / 3 * PCSX_PNG_ROW_BYTES + 1;
        for (int x = 0; x < MENU_BOX_W; x++)
        {
            const uint8_t *p = row + x * 4 / 3 * 3;
            menu.thumb[y * MENU_BOX_W + x] = (p[0] >> 3) << 11 | (p[1] >> 2) << 5 | p[2] >> 3;
        }
    }
}

/* Picture buffers, only while the menu is open; without them the box shows
   no picture. */
static void picture_buffers(bool open)
{
    if (open)
    {
        menu.thumb = heap_caps_malloc(MENU_BOX_W * MENU_BOX_H * 2,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        menu.picture_work = heap_caps_malloc(p4_state_picture_bytes(),
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (menu.thumb && menu.picture_work)
            return;
        ESP_LOGW(TAG, "No memory for state pictures");
    }
    heap_caps_free(menu.thumb);
    heap_caps_free(menu.picture_work);
    menu.thumb = NULL;
    menu.picture_work = NULL;
    menu.slot_picture = false;
}

/* The marquee follows the main page's game name or the list's cursor name. */
static void reset_marquee(void)
{
    p4_ui_marquee_reset(&menu.marquee, esp_timer_get_time());
}

#if CONFIG_PCSX_P4_USB_BT
static const char *bt_error_text(enum p4_bt_error error)
{
    switch (error)
    {
    case P4_BT_INIT_FAILED: return "Bluetooth initialization failed";
    case P4_BT_INIT_TIMEOUT: return "Bluetooth initialization timed out";
    case P4_BT_NO_CLASSIC: return "Adapter needs Bluetooth Classic";
    case P4_BT_CONNECT_FAILED: return "Connection failed. Try pairing again";
    case P4_BT_CONNECT_TIMEOUT: return "Connection timed out. Try again";
    case P4_BT_STORAGE_FAILED: return "Could not save Bluetooth settings";
    case P4_BT_LAYOUT_FAILED: return "Could not read controller layout";
    case P4_BT_UNSUPPORTED: return "Not a supported controller";
    default: return "";
    }
}

/* Starts on the connected pad. */
static void bt_open(void)
{
    p4_bt_get_info(&bt);
    bt_selected = 0;
    bt_confirm = -1;
    bt_poll_us = 0;
    for (unsigned i = 0; i < bt.count; i++)
        if (!memcmp(bt.devices[i].address, bt.active, 6))
            bt_selected = i;
    snprintf(menu.message, sizeof(menu.message), "%s", bt.error ? bt_error_text(bt.error)
            : bt.state == P4_BT_ABSENT ? "Connect a USB Bluetooth adapter" : "");
}

/* Leaving the page stops a search, also one still queued; connections
   finish in the background. */
static void bt_close(void)
{
    p4_bt_stop_search();
    bt_confirm = -1;
}

/* Every 200 ms on the page: shows changes and ends an unanswered confirm. */
static void bt_poll(int64_t now)
{
    struct p4_bt_info info;

    if (menu.page != PAGE_BT || now < bt_poll_us)
        return;
    bt_poll_us = now + 200000;
    p4_bt_get_info(&info);
    bool expired = bt_confirm >= 0 && now >= bt_confirm_us;
    if (!expired && !memcmp(&info, &bt, sizeof(info)))
        return;
    if (bt_selected >= info.count)
        bt_selected = 0;
    if (expired || info.state == P4_BT_ABSENT || info.state == P4_BT_STARTING)
        bt_confirm = -1;
    if (bt_confirm < 0 && (expired || info.completed != bt.completed || info.state != bt.state
            || info.error != bt.error))
    {
        const char *text = "";

        if (info.error)
            text = bt_error_text(info.error);
        else if (info.state == P4_BT_ABSENT)
            text = "Connect a USB Bluetooth adapter";
        else if (info.state == P4_BT_SEARCHING)
            text = "Share/Create + PS, then select a pad";
        else if (info.state == P4_BT_CONNECTING)
            text = "Connecting...";
        else if (info.state == P4_BT_CONNECTED)
            text = "Controller connected";
        else if (bt.state == P4_BT_SEARCHING && info.state == P4_BT_IDLE)
        {
            bool found = false;

            for (unsigned i = 0; i < info.count; i++)
                found |= info.devices[i].found;
            text = found ? "Select a pad, then Pair / Connect" : "No controllers found";
        }
        else if (info.completed != bt.completed)
            text = "Done";
        snprintf(menu.message, sizeof(menu.message), "%s", text);
    }
    bt = info;
    redraw();
}

/* Forget items wait 5 s for a second A; B cancels. */
static void bt_action(enum item item)
{
    const uint8_t *address = bt.count ? bt.devices[bt_selected].address : NULL;
    enum p4_bt_action action;

    if (bt.state < P4_BT_IDLE || bt.state > P4_BT_CONNECTED)
    {
        show(bt.error ? bt_error_text(bt.error) : "Bluetooth adapter is not ready");
        return;
    }
    bool busy = bt.state == P4_BT_CONNECTED || bt.state == P4_BT_CONNECTING;
    switch (item)
    {
    case ITEM_BT_SEARCH:
        if (busy)
        {
            show("Disconnect before searching");
            return;
        }
        action = bt.state == P4_BT_SEARCHING ? P4_BT_STOP_SEARCH : P4_BT_SEARCH;
        break;
    case ITEM_BT_CONNECT:
        if (!address)
        {
            show("Search for a controller first");
            return;
        }
        if (busy)
        {
            show("Disconnect the current controller first");
            return;
        }
        action = P4_BT_CONNECT;
        break;
    case ITEM_BT_DISCONNECT:
        action = P4_BT_DISCONNECT;
        break;
    case ITEM_BT_AUTO:
        action = bt.auto_connect ? P4_BT_AUTO_OFF : P4_BT_AUTO_ON;
        break;
    case ITEM_BT_FORGET:
    case ITEM_BT_FORGET_ALL:
        if (item == ITEM_BT_FORGET && !address)
            return;
        /* A second A after the deadline asks again. */
        if (bt_confirm != (int)item || esp_timer_get_time() >= bt_confirm_us)
        {
            bt_confirm = item;
            bt_confirm_us = esp_timer_get_time() + 5000000;
            show(item == ITEM_BT_FORGET ? "A: Forget this pad?  B: Cancel"
                    : "A: Forget all pads?  B: Cancel");
            return;
        }
        bt_confirm = -1;
        action = item == ITEM_BT_FORGET ? P4_BT_FORGET : P4_BT_FORGET_ALL;
        break;
    default:
        return;
    }
    show(p4_bt_request(action, address) ? "Working..." : "Bluetooth is busy. Try again");
}

#endif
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
#if CONFIG_PCSX_P4_USB_BT
    if (page == PAGE_BT)
        bt_open();
#endif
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
#if CONFIG_PCSX_P4_WIFI
    if (page == PAGE_WIFI)
    {
        p4_settings_wifi(&wifi_saved);
        wifi = wifi_saved;
        wifi_status[0] = '\0';
    }
#endif
    reset_marquee();
    redraw();
#if CONFIG_PCSX_P4_WIFI
    /* A saved network is joined right away. */
    if (page == PAGE_WIFI && wifi.ssid[0])
        wifi_connect();
#endif
}

/* False on the main page: Back then closes the menu. */
static bool close_page(void)
{
    if (!menu.depth)
        return false;
#if CONFIG_PCSX_P4_WIFI
    if (menu.page == PAGE_WIFI)
        wifi_close();
#endif
#if CONFIG_PCSX_P4_USB_BT
    if (menu.page == PAGE_BT)
        bt_close();
#endif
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
#if CONFIG_PCSX_P4_WIFI
    wifi_close();
#endif
#if CONFIG_PCSX_P4_USB_BT
    if (menu.page == PAGE_BT)
        bt_close();
#endif
    menu.open = false;
    menu.pending = PENDING_NONE;
    p4_lcd_menu_close(menu.saved);
    picture_buffers(false);
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    /* Contacts held now do not reach the resumed game. */
    p4_board_virtual_pad_cancel();
    atomic_store(&touch_blocked, false);
#endif
#if CONFIG_PCSX_P4_USB_PAD
    p4_board_usb_pad_cancel();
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

static void step_frame_rate(int step)
{
    int i = (int)frame_rate_index(atomic_load(&frame_rate));
    set_frame_rate(frame_rates[(i + (int)FRAME_RATES + step) % FRAME_RATES].rate);
    build_rows();
}

static void step_threshold(int step)
{
    int threshold = (int)atomic_load(&frame_rate_threshold) + step * THRESHOLD_STEP;

    threshold = threshold < THRESHOLD_MIN ? THRESHOLD_MIN
            : threshold > THRESHOLD_MAX ? THRESHOLD_MAX : threshold;
    set_frame_rate_threshold((unsigned)threshold);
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
#if CONFIG_PCSX_P4_USB_BT
    bt_confirm = -1;
    if (menu.page == PAGE_BT)
        menu.message[0] = '\0';
#endif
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
    else if (menu.items[menu.cursor] == ITEM_FRAME_RATE)
        step_frame_rate(right ? 1 : -1);
    else if (menu.items[menu.cursor] == ITEM_AUTO_THRESHOLD)
        step_threshold(right ? 1 : -1);
    else if (menu.items[menu.cursor] == ITEM_STALLS)
        atomic_store(&stalls_on, !atomic_load(&stalls_on));
    else if (menu.items[menu.cursor] == ITEM_INTERLACE)
        step_interlace(right ? 1 : -1);
#if CONFIG_PCSX_GPU_APPROX
    else if (menu.items[menu.cursor] == ITEM_APPROX)
        pcsx_control_set_gpu_approx((enum pcsx_gpu_approx)((pcsx_control_gpu_approx()
                + (right ? 1 : PCSX_GPU_APPROX_MODES - 1)) % PCSX_GPU_APPROX_MODES));
    else if (menu.items[menu.cursor] == ITEM_FLAT_DIFF)
        pcsx_control_set_gpu_approx_flat(flat_diff_step(pcsx_control_gpu_approx_flat(), right));
#endif
    else if (menu.items[menu.cursor] == ITEM_AUTO_SAVE)
        atomic_store(&state_auto_save, !atomic_load(&state_auto_save));
    else if (menu.items[menu.cursor] == ITEM_AUTO_LOAD)
        atomic_store(&state_auto_load, !atomic_load(&state_auto_load));
#if CONFIG_PCSX_P4_USB_BT
    else if (menu.items[menu.cursor] == ITEM_BT_DEVICE && bt.count)
        bt_selected = (bt_selected + (right ? 1 : bt.count - 1)) % bt.count;
    else if (menu.items[menu.cursor] == ITEM_BT_AUTO)
        p4_bt_request(bt.auto_connect ? P4_BT_AUTO_OFF : P4_BT_AUTO_ON, NULL);
#endif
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
        /* Auto, then 0 to 9 */
        if (right)
            menu.slot = menu.slot == MENU_AUTO_SLOT ? 0 : menu.slot == 9 ? MENU_AUTO_SLOT
                    : menu.slot + 1;
        else
            menu.slot = menu.slot == MENU_AUTO_SLOT ? 9 : menu.slot == 0 ? MENU_AUTO_SLOT
                    : menu.slot - 1;
        atomic_store(&state_slot, menu.slot);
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
    snprintf(text, sizeof(text), "%s slot %s...", load ? "Loading" : "Saving",
            slot_name(menu.slot));
    show(text);
}

#if CONFIG_PCSX_P4_WIFI
/* The game writes the settings file between frames: it is held for the
   write. */
static bool save_wifi(const struct p4_settings_wifi *value)
{
    if (!pcsx_control_hold(MENU_HOLD_MS))
        return false;
    bool saved = p4_settings_set_wifi(value);
    pcsx_control_release();
    return saved;
}

/* Waits for a connection in progress, then stops Wi-Fi. */
static void wifi_close(void)
{
    if (atomic_load(&wifi_job) == WIFI_BUSY)
    {
        /* Startup and any RPC in flight must finish before the radio stops. */
        atomic_store(&wifi_cancel, true);
        show("Stopping Wi-Fi...");
        while (atomic_load(&wifi_job) == WIFI_BUSY)
        {
            p4_wifi_cancel();
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    atomic_store(&wifi_job, WIFI_IDLE);
    if (wifi_on)
    {
        p4_wifi_close();
        wifi_on = false;
    }
}

/* Wi-Fi starts on the first action that needs it. */
static bool wifi_start(void)
{
    if (wifi_on)
        return true;
    show("Starting Wi-Fi...");
    wifi_on = p4_wifi_open() == ESP_OK;
    if (!wifi_on)
        show("Wi-Fi did not start");
    return wifi_on;
}

static void wifi_task(void *arg)
{
    esp_err_t result = ESP_OK;

    (void)arg;
    if (!wifi_on)
    {
        result = p4_wifi_open();
        wifi_on = result == ESP_OK;
    }
    if (result == ESP_OK && atomic_load(&wifi_cancel))
        result = ESP_ERR_INVALID_STATE;
    if (result == ESP_OK)
        /* A typed password comes before a kept key. */
        result = p4_wifi_connect(wifi_try.ssid,
                wifi_try.password[0] ? wifi_try.password : wifi_try.psk,
                wifi_address, sizeof(wifi_address), wifi_psk, sizeof(wifi_psk));
    wifi_result = result;
    atomic_store(&wifi_job, WIFI_DONE);
    vTaskDeleteWithCaps(NULL);
}

static void wifi_connect(void)
{
    if (!wifi.ssid[0])
    {
        show("Choose a network first");
        return;
    }
    wifi_try = wifi;
    snprintf(wifi_status, sizeof(wifi_status), "...");
    atomic_store(&wifi_cancel, false);
    atomic_store(&wifi_job, WIFI_BUSY);
    /* Stacks of the Wi-Fi tasks are in PSRAM: they use no flash. */
    if (xTaskCreatePinnedToCoreWithCaps(wifi_task, "pcsx_wifi", 4096, NULL, tskIDLE_PRIORITY + 2,
            NULL, tskNO_AFFINITY, MALLOC_CAP_SPIRAM) != pdPASS)
    {
        atomic_store(&wifi_job, WIFI_IDLE);
        wifi_status[0] = '\0';
        show("Wi-Fi did not start");
        return;
    }
    show(wifi_on ? "Connecting..." : "Starting Wi-Fi, connecting...");
}

/* Shows how a connection ended; a network that joins is saved. */
static void wifi_poll(void)
{
    char message[sizeof(menu.message)];

    if (atomic_load(&wifi_job) != WIFI_DONE)
        return;
    atomic_store(&wifi_job, WIFI_IDLE);
    if (wifi_result == ESP_OK)
    {
        snprintf(wifi_status, sizeof(wifi_status), "%s", wifi_address);
        snprintf(message, sizeof(message), "Connected, IPv4 %s", wifi_address);
        /* A WPA2 passphrase that joined is kept as its key only. */
        if (wifi_psk[0])
        {
            wifi_try.password[0] = '\0';
            memcpy(wifi_try.psk, wifi_psk, sizeof(wifi_try.psk));
        }
        else if (wifi_try.password[0])
            wifi_try.psk[0] = '\0';
        memset(wifi_psk, 0, sizeof(wifi_psk));
        wifi = wifi_try;
        if (strcmp(wifi_try.ssid, wifi_saved.ssid)
                || strcmp(wifi_try.password, wifi_saved.password)
                || strcmp(wifi_try.psk, wifi_saved.psk))
        {
            if (save_wifi(&wifi_try))
                wifi_saved = wifi_try;
            else
                snprintf(message, sizeof(message), "Connected, not saved");
        }
    }
    else
    {
        const char *status = "Failed";
        const char *reason = "Not connected";

        if (!wifi_on)
        {
            status = "Off";
            reason = "Wi-Fi did not start";
        }
        else if (wifi_result == ESP_ERR_NOT_FOUND)
        {
            status = "Not found";
            reason = "Network not found";
        }
        else if (wifi_result == ESP_ERR_INVALID_ARG)
        {
            status = "Refused";
            reason = "Not connected: check the password";
        }
        else if (wifi_result == ESP_ERR_TIMEOUT)
        {
            status = "No answer";
            reason = "Not connected: no answer";
        }
        snprintf(wifi_status, sizeof(wifi_status), "%s", status);
        snprintf(message, sizeof(message), "%s", reason);
    }
    show(message);
}

/* Runs in the screen task. Returns how the screen it opened ended; Home
   and the console leave the menu. */
static enum p4_ui_exit wifi_action(enum item item)
{
    enum p4_ui_exit exit = P4_UI_DONE;
    char title[48];

    if (atomic_load(&wifi_job) == WIFI_BUSY)
    {
        show("Connecting, please wait");
        return P4_UI_BACK;
    }
    /* Once not busy, the worker cannot publish another result. */
    wifi_poll();
    switch (item)
    {
    case ITEM_WIFI_NETWORK:
    {
        char ssid[sizeof(wifi.ssid)];

        if (!wifi_start())
            return P4_UI_BACK;
        exit = p4_wifi_ui_choose(menu.picture, menu.saved, ssid, sizeof(ssid));
        if (exit == P4_UI_DONE && strcmp(ssid, wifi.ssid))
        {
            /* Another network needs its own password. */
            memcpy(wifi.ssid, ssid, sizeof(wifi.ssid));
            wifi.password[0] = '\0';
            wifi.psk[0] = '\0';
            wifi_status[0] = '\0';
        }
        break;
    }
    case ITEM_WIFI_PASSWORD:
        snprintf(title, sizeof(title), "Password for %s",
                wifi.ssid[0] ? wifi.ssid : "the network");
        /* A kept key cannot be shown: typing starts over. */
        exit = p4_keyboard_run(menu.picture, menu.saved, title, wifi.password,
                sizeof(wifi.password), true);
        if (exit == P4_UI_DONE)
            wifi_status[0] = '\0';
        break;
    case ITEM_WIFI_CONNECT:
        wifi_connect();
        return P4_UI_DONE;
    case ITEM_WIFI_FORGET:
        /* Forgetting is saved at once, and leaves the network. */
        if (wifi_on)
        {
            p4_wifi_close();
            wifi_on = false;
        }
        memset(&wifi, 0, sizeof(wifi));
        wifi_status[0] = '\0';
        if (!save_wifi(&wifi))
        {
            show("Not saved");
            return P4_UI_DONE;
        }
        wifi_saved = wifi;
        break;
    default:
        return P4_UI_BACK;
    }
    if (exit == P4_UI_RESUME || exit == P4_UI_QUIT)
        return exit;
    menu.message[0] = '\0';
    redraw();
    return exit;
}

static void screen_task(void *arg)
{
    (void)arg;
    if (screen.item == ITEM_TRANSFER)
    {
        /* The game stops between frames, and its state requests and other
           holds are busy, until the console releases it. */
        screen.hold = card_held || pcsx_control_hold(MENU_HOLD_MS);
        /* The memory card is stored first, and its files are left alone
           while the server runs. A game still held from an earlier session
           has not run since (an unsettled card stays suspended). */
        screen.card_saved = screen.hold && (card_held || pcsx_memcard_commit() == ESP_OK);
        if (screen.card_saved)
        {
            struct p4_transfer_status status;

            pcsx_memcard_suspend();
            screen.exit = p4_transfer_ui_run(menu.picture, menu.saved, &screen.changed,
                    &screen.unsettled);
            /* Unsettled: the card stays suspended with the game held. */
            p4_transfer_status(&status);
            if (!screen.unsettled)
                pcsx_memcard_resume(status.card_changed);
        }
        else
            screen.exit = P4_UI_BACK;
    }
    else
        screen.exit = wifi_action(screen.item);
    atomic_store(&screen.state, SCREEN_ENDED);
    vTaskDeleteWithCaps(NULL);
}

static void start_screen(enum item item)
{
    screen.item = item;
    screen.exit = P4_UI_BACK;
    screen.hold = screen.changed = screen.unsettled = screen.card_saved = false;
    /* Buttons held now are not presses on the screen. */
    atomic_store(&screen.held, menu.held);
    atomic_store(&screen.home, false);
    atomic_store(&screen.home_reads, 0);
    atomic_store(&screen.quit, false);
    atomic_store(&screen.state, SCREEN_RUNNING);
    menu.repeat = 0;
    /* Stack in PSRAM: the screens draw, use files on the SD card and the Wi-Fi API, no
       flash. */
    if (xTaskCreatePinnedToCoreWithCaps(screen_task, "pcsx_menu_ui", SCREEN_STACK, NULL,
            tskIDLE_PRIORITY + 1, NULL, tskNO_AFFINITY, MALLOC_CAP_SPIRAM) != pdPASS)
    {
        atomic_store(&screen.state, SCREEN_IDLE);
        show("Not enough memory");
    }
}
#endif

/* A on the cursor row */
static void activate(void)
{
    if (!menu.rows)
        return;
    if (menu.page == PAGE_GAMES)
    {
        char folder[P4_GAME_NAME + 8];

        /* Saved for every boot; the board restarts. The game is held while
           its card and auto state are saved on the frontend task. */
        snprintf(folder, sizeof(folder), "keep %s", menu.games[menu.cursor]);
        if (!pcsx_control_hold(MENU_HOLD_MS))
        {
            show("Busy");
            return;
        }
        show("Starting...");
        p4_game_change(folder, show);
        pcsx_control_release();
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
#if CONFIG_PCSX_P4_USB_BT
    case ITEM_BT:
        open_page(PAGE_BT);
        break;
    case ITEM_BT_SEARCH:
    case ITEM_BT_CONNECT:
    case ITEM_BT_DISCONNECT:
    case ITEM_BT_AUTO:
    case ITEM_BT_FORGET:
    case ITEM_BT_FORGET_ALL:
        bt_action(menu.items[menu.cursor]);
        break;
#endif
#if CONFIG_PCSX_P4_WIFI
    case ITEM_WIFI:
        open_page(PAGE_WIFI);
        break;
    case ITEM_TRANSFER:
    case ITEM_WIFI_NETWORK:
    case ITEM_WIFI_PASSWORD:
    case ITEM_WIFI_CONNECT:
    case ITEM_WIFI_FORGET:
        start_screen(menu.items[menu.cursor]);
        break;
#endif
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
        snprintf(text, sizeof(text), "Saved slot %s", slot_name(menu.request_slot));
    else if (load && result == PCSX_MEMCARD_NOT_SAVED)
        snprintf(text, sizeof(text), "Not loaded: card save failed");
    else
        snprintf(text, sizeof(text), "%s slot %s failed", load ? "Load" : "Save",
                slot_name(menu.request_slot));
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
    menu.slot = atomic_load(&state_slot);
    picture_buffers(true);
    read_slot();
    reset_marquee();
    redraw();
    return true;
}

#if CONFIG_PCSX_P4_WIFI
/* Applies how a screen ended, after its task. */
static void end_screen(void)
{
    atomic_store(&screen.state, SCREEN_IDLE);
    /* Buttons still held are not presses on the page. */
    menu.held = (uint16_t)atomic_load(&screen.held);
    menu.repeat = 0;
    if (screen.item == ITEM_TRANSFER)
    {
        if (!screen.hold)
        {
            show("Busy");
            return;
        }
        if (!screen.card_saved)
        {
            if (!card_held)
                pcsx_control_release();
            show("Memory card not saved");
            return;
        }
        /* A file may be only in the upload backup, or handlers may still
           run: nothing runs. */
        if (screen.unsettled)
        {
            card_held = true;
            show("Card not settled: restart the board");
            return;
        }
        /* New files of this game take effect from a fresh start; nothing
           runs with them before. */
        if (screen.changed || card_held)
        {
            show("Restarting the game...");
            p4_game_restart();
            card_held = true;
            show("Cannot restart: restart the board");
            return;
        }
        pcsx_control_release();
        if (screen.exit == P4_UI_QUIT)
            return;
        if (screen.exit == P4_UI_RESUME)
        {
            close_menu(true);
            return;
        }
        /* Uploads may have brought new games. */
        menu.game_count = p4_game_folders(menu.games, MENU_GAMES);
        menu.game_current = current_game();
        build_rows();
        redraw();
        return;
    }
    if (screen.exit == P4_UI_RESUME)
        close_menu(true);
}

/* Ends a running screen for the console and waits for its task. */
static void stop_screen(void)
{
    if (!screen_running())
        return;
    atomic_store(&screen.quit, true);
    while (atomic_load(&screen.state) == SCREEN_RUNNING)
        vTaskDelay(pdMS_TO_TICKS(10));
    end_screen();
}

/* Home stays until the screen ends. Its bit shows on every second read,
   so a loop sees it pressed whatever its last read held. */
uint32_t p4_menu_screen_input(void)
{
    uint32_t input = atomic_load(&screen.held);

    if (atomic_load(&screen.home) && atomic_fetch_add(&screen.home_reads, 1) & 1)
        input |= P4_MENU_INPUT_HOME;
    return input;
}

bool p4_menu_screen_quit(void)
{
    return atomic_load(&screen.quit);
}

void p4_menu_screen_backdrop(uint16_t *pixels, const uint16_t *frame)
{
    p4_ui_backdrop(pixels, frame);
    layers_begin(pixels);
}

void p4_menu_screen_draw(const uint16_t *pixels)
{
    layers_end();
    esp_err_t result = p4_lcd_menu_present(pixels);
    if (result != ESP_OK)
        ESP_LOGW(TAG, "Menu draw failed: %s", esp_err_to_name(result));
}
#endif

bool p4_menu_toggle(uint16_t buttons)
{
    if (menu.open)
    {
#if CONFIG_PCSX_P4_WIFI
        /* The screen ends first, as for its own Home. */
        if (screen_running())
        {
            atomic_store(&screen.home, true);
            return true;
        }
#endif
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
#if CONFIG_PCSX_P4_WIFI
    if (screen_running())
    {
        atomic_store(&screen.held, buttons);
        return true;
    }
#endif
    if (pressed & PCSX_SERIAL_B)
    {
#if CONFIG_PCSX_P4_USB_BT
        if (bt_confirm >= 0)
        {
            bt_confirm = -1;
            show("Canceled");
            return true;
        }
#endif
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
#if CONFIG_PCSX_P4_WIFI
    if (menu.open)
        stop_screen();
#endif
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

bool p4_menu_screen_active(void)
{
#if CONFIG_PCSX_P4_WIFI
    return screen_running();
#else
    return false;
#endif
}

void p4_menu_tick(void)
{
    int64_t now = esp_timer_get_time();

    if (!menu.open)
        return;
#if CONFIG_PCSX_P4_WIFI
    if (screen_running())
    {
        if (atomic_load(&screen.state) == SCREEN_ENDED)
            end_screen();
        else if (now - menu.input_us > PCSX_SERIAL_HOLD_US)
            atomic_store(&screen.held, 0);
        return;
    }
    wifi_poll();
#endif
#if CONFIG_PCSX_P4_USB_BT
    bt_poll(now);
#endif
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
#if CONFIG_PCSX_P4_WIFI
    /* The screen task owns the page while it runs. */
    if (menu.open && screen_running())
    {
        ESP_LOGI(TAG, "Menu open, screen=%s", item_names[screen.item]);
        return;
    }
#endif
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

    frame_rate_init();
    state_auto_init();
    auto_save_saved = atomic_load(&state_auto_save);
    auto_load_saved = atomic_load(&state_auto_load);
    state_slot_saved = 0;
    if (p4_setting_get("state_slot", text, sizeof(text)))
    {
        long n = strtol(text, &end, 10);
        if (!strcmp(text, "auto"))
            state_slot_saved = MENU_AUTO_SLOT;
        else if (end != text && !*end && n >= 0 && n <= 9)
            state_slot_saved = (unsigned)n;
    }
    atomic_store(&state_slot, state_slot_saved);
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
#if CONFIG_PCSX_GPU_APPROX
    approx_saved = approx_init();
#endif
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    pad_init();
#endif
}

#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* Saves a changed pad choice; without touch the choices keep their
   defaults, so nothing is saved. */
static bool pad_upkeep(bool force)
{
    bool pad = p4_board_virtual_pad_enabled(), saved = true;
    unsigned opacity = p4_board_virtual_pad_opacity();
    char text[12];

    if (!save_due(pad != pad_saved, SAVE_PAD, force)
            && !save_due(opacity != pad_opacity_saved, SAVE_PAD_OPACITY, force))
        return true;
    pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
    if (save_due(pad != pad_saved, SAVE_PAD, force))
    {
        saved &= save(SAVE_PAD, "virtual_pad", pad ? "on" : "off");
        pad_saved = pad;
    }
    if (save_due(opacity != pad_opacity_saved, SAVE_PAD_OPACITY, force))
    {
        snprintf(text, sizeof(text), "%u", opacity);
        saved &= save(SAVE_PAD_OPACITY, "virtual_pad_opacity", text);
        pad_opacity_saved = opacity;
    }
    return saved;
}
#endif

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

bool p4_menu_screen_active(void)
{
    return false;
}

void p4_menu_tick(void)
{
}

void p4_menu_status(void)
{
}

void p4_menu_init(void)
{
    frame_rate_init();
    state_auto_init();
#if CONFIG_PCSX_GPU_APPROX
    approx_init();
#endif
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

static void refresh_frame_rate(void)
{
#if CONFIG_PCSX_P4_MENU
    if (menu.open && menu.page == PAGE_SETTINGS)
    {
        build_rows();
        redraw();
    }
#endif
}

bool p4_menu_set_frame_rate(const char *key)
{
    int rate;

    if (!parse_frame_rate(key, &rate))
        return false;
    set_frame_rate(rate);
    refresh_frame_rate();
    return true;
}

bool p4_menu_set_frame_rate_threshold(unsigned threshold)
{
    if (threshold < THRESHOLD_MIN || threshold > THRESHOLD_MAX || threshold % THRESHOLD_STEP)
        return false;
    set_frame_rate_threshold(threshold);
    refresh_frame_rate();
    return true;
}

/* Writes the changed choices, and with force the failed ones; false when
   a write failed. */
static bool settings_save(bool force)
{
    int rate = atomic_load(&frame_rate);
    unsigned threshold = atomic_load(&frame_rate_threshold);
    bool save_rate = save_due(rate != rate_saved || migrate_rate, SAVE_FRAME_RATE, force);
    bool save_threshold = save_due(threshold != threshold_saved || migrate_threshold,
            SAVE_THRESHOLD, force);
    bool saved = true;
    char text[12];

#if CONFIG_PCSX_P4_MENU
    bool stalls = atomic_load(&stalls_on);
    int interlace = atomic_load(&interlace_mode);
#if CONFIG_PCSX_GPU_APPROX
    int approx = pcsx_control_gpu_approx(), flat_diff = pcsx_control_gpu_approx_flat();
#else
    int approx = 0, approx_saved = 0, flat_diff = 0, flat_diff_saved = 0;
#endif
    unsigned slot = atomic_load(&state_slot);
    bool auto_save = atomic_load(&state_auto_save), auto_load = atomic_load(&state_auto_load);
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    saved = pad_upkeep(force);
#endif
    if (!save_rate && !save_threshold && stalls == stalls_saved
            && interlace == interlace_saved && approx == approx_saved
            && flat_diff == flat_diff_saved && slot == state_slot_saved
            && auto_save == auto_save_saved && auto_load == auto_load_saved
            && !(force && save_failed))
        return saved;
#else
    if (!save_rate && !save_threshold)
        return true;
#endif
    pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
    if (save_rate)
    {
        saved &= save(SAVE_FRAME_RATE, "frame_rate", frame_rates[frame_rate_index(rate)].key);
        rate_saved = rate;
        migrate_rate = false;
    }
    if (save_threshold)
    {
        snprintf(text, sizeof(text), "%u", threshold);
        saved &= save(SAVE_THRESHOLD, "frame_rate_threshold", text);
        threshold_saved = threshold;
        migrate_threshold = false;
    }
#if CONFIG_PCSX_P4_MENU
    if (save_due(stalls != stalls_saved, SAVE_STALLS, force))
    {
        saved &= save(SAVE_STALLS, "stalls", stalls ? "on" : "off");
        stalls_saved = stalls;
    }
    if (save_due(interlace != interlace_saved, SAVE_INTERLACE, force))
    {
        saved &= save(SAVE_INTERLACE, "interlace", interlace_keys[interlace]);
        interlace_saved = interlace;
    }
#if CONFIG_PCSX_GPU_APPROX
    if (save_due(approx != approx_saved, SAVE_APPROX, force))
    {
        saved &= save(SAVE_APPROX, "gpu_approx", approx_keys[approx]);
        approx_saved = approx;
    }
    if (save_due(flat_diff != flat_diff_saved, SAVE_FLAT_DIFF, force))
    {
        snprintf(text, sizeof(text), "%d", flat_diff);
        saved &= save(SAVE_FLAT_DIFF, "gpu_flat_diff", text);
        flat_diff_saved = flat_diff;
    }
#endif
    if (save_due(slot != state_slot_saved, SAVE_SLOT, force))
    {
        saved &= save(SAVE_SLOT, "state_slot", slot == MENU_AUTO_SLOT ? "auto" : slot_name(slot));
        state_slot_saved = slot;
    }
    if (save_due(auto_save != auto_save_saved, SAVE_AUTO_SAVE, force))
    {
        saved &= save(SAVE_AUTO_SAVE, "state_auto_save", auto_save ? "on" : "off");
        auto_save_saved = auto_save;
    }
    if (save_due(auto_load != auto_load_saved, SAVE_AUTO_LOAD, force))
    {
        saved &= save(SAVE_AUTO_LOAD, "state_auto_load", auto_load ? "on" : "off");
        auto_load_saved = auto_load;
    }
#endif
    return saved;
}

void p4_menu_upkeep(void)
{
    if (!pcsx_profile_quiet())
        settings_save(false);
}

bool p4_menu_settings_save(void)
{
    return settings_save(true);
}
