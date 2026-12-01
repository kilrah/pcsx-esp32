/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_menu.c with Wi-Fi on, on the fakes of
   menu_test.c: the rows, the Wi-Fi page and its values, the screen task
   with the real keyboard and network list, input and home handed to the
   screen, the console closing the menu during a screen, the connection
   task and its results, saving the network under a hold, and File
   Transfer under a hold with the restart after a change of the running
   game's files. Tasks run when the test or a waiting console calls them. */

#include <setjmp.h>

#define MENU_TEST_NO_MAIN
#include "menu_test.c"

/* The game hold: menu_test.c */

/* Tasks wait until called, at most one of each name. */
static struct
{
    TaskFunction_t fn;
    const char *name;
} tasks[2];
static bool in_task, task_fails;
static unsigned task_creates;

static int waiting(const char *name)
{
    for (int i = 0; i < 2; i++)
        if (tasks[i].fn && (!name || !strcmp(tasks[i].name, name)))
            return i;
    return -1;
}

BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t task, const char *name,
        uint32_t stack, void *arg, unsigned priority, TaskHandle_t *handle, int core, unsigned caps)
{
    /* Wi-Fi task stacks are in PSRAM. */
    assert(caps == MALLOC_CAP_SPIRAM && core == tskNO_AFFINITY);
    if (task_fails)
        return pdFAIL;
    assert(waiting(name) < 0 && !arg && !handle);
    assert(!strcmp(name, "pcsx_menu_ui") ? stack == 6144 && priority == 1
            : !strcmp(name, "pcsx_wifi") && stack == 4096 && priority == 2);
    int i = tasks[0].fn ? 1 : 0;
    assert(!tasks[i].fn);
    tasks[i].fn = task;
    tasks[i].name = name;
    task_creates++;
    return pdPASS;
}

void vTaskDeleteWithCaps(TaskHandle_t task)
{
    assert(!task);
}

static void run_task(const char *name)
{
    int i = waiting(name);

    assert(i >= 0);
    TaskFunction_t task = tasks[i].fn;
    tasks[i].fn = NULL;
    bool was_in_task = in_task;
    in_task = true;
    task(NULL);
    in_task = was_in_task;
}

/* What the console does while a screen polls: one step per poll */
enum step_kind
{
    STEP_INPUT,
    STEP_HOME
};
static struct
{
    enum step_kind kind;
    uint16_t buttons;
} steps[32];
static int step_count, step_at, polls;

static void step(enum step_kind kind, uint16_t buttons)
{
    assert(step_count < 32);
    steps[step_count].kind = kind;
    steps[step_count++].buttons = buttons;
}

/* A press and its release on the screen */
static void tap(uint16_t buttons)
{
    step(STEP_INPUT, buttons);
    step(STEP_INPUT, 0);
}

/* With the touch pad: checks the board's background and menu layer against
   the shown picture at each screen poll (pad_check). */
static bool pad_check;
static unsigned pad_checks;
static void check_pad_layers(void);

void vTaskDelay(TickType_t ticks)
{
    if (in_task && pad_check)
        check_pad_layers();
    now_us += (int64_t)ticks * 1000;
    if (!in_task)
    {
        /* The console waits: a waiting task runs. */
        if (waiting(NULL) >= 0)
            run_task(tasks[waiting(NULL)].name);
        return;
    }
    assert(++polls < 10000);
    if (step_at == step_count)
        return;
    if (steps[step_at].kind == STEP_HOME)
        assert(p4_menu_toggle(0));
    else
        assert(p4_menu_input(steps[step_at].buttons));
    step_at++;
}

/* Runs the screen to its end with the steps given, then the console tick. */
static void run_screen(void)
{
    run_task("pcsx_menu_ui");
    /* Only the release of the last press may be left. */
    assert(step_at >= step_count - 1);
    step_count = step_at = 0;
    assert(atomic_load(&screen.state) == SCREEN_ENDED);
    p4_menu_tick();
    assert(atomic_load(&screen.state) == SCREEN_IDLE);
}

/* Wi-Fi */
static esp_err_t open_result = ESP_OK, connect_result = ESP_OK;
static unsigned wifi_opens, wifi_closes, wifi_cancels, scans;
static char used_ssid[33], used_password[65];
static bool give_psk;
#define PSK "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"

esp_err_t p4_wifi_open(void)
{
    wifi_opens++;
    return open_result;
}

/* Home while the scan runs, before the list reads its first buttons */
static bool home_in_scan;

size_t p4_wifi_scan(struct p4_wifi_ap *aps, size_t max)
{
    static const char *const names[] = {"Home", "Cafe"};

    scans++;
    if (home_in_scan)
        assert(p4_menu_toggle(0));
    for (size_t i = 0; i < 2; i++)
    {
        snprintf(aps[i].ssid, sizeof(aps[i].ssid), "%s", names[i]);
        aps[i].rssi = -50;
        aps[i].secure = true;
    }
    return 2;
}

esp_err_t p4_wifi_connect(const char *ssid, const char *password, char *address, size_t size,
        char *psk, size_t psk_size)
{
    assert(psk_size == 65);
    snprintf(used_ssid, sizeof(used_ssid), "%s", ssid);
    snprintf(used_password, sizeof(used_password), "%s", password);
    psk[0] = '\0';
    if (connect_result != ESP_OK)
        return connect_result;
    snprintf(address, size, "192.168.1.9");
    if (give_psk)
        snprintf(psk, psk_size, PSK);
    return ESP_OK;
}

void p4_wifi_cancel(void)
{
    wifi_cancels++;
}

void p4_wifi_close(void)
{
    wifi_closes++;
}

/* The settings file */
static struct p4_settings_wifi stored;
static unsigned wifi_writes;

void p4_settings_wifi(struct p4_settings_wifi *value)
{
    *value = stored;
}

bool p4_settings_set_wifi(const struct p4_settings_wifi *value)
{
    stored = *value;
    wifi_writes++;
    return true;
}

/* The memory card: stored before File Transfer, suspended while it runs,
   resumed after unless the card is unsettled. */
static esp_err_t card_commit_result = ESP_OK;
static unsigned card_commits, card_suspends, card_resumes;
static bool card_suspended, card_resume_changed, transfer_card_changed;
esp_err_t pcsx_memcard_commit(void)
{
    assert(!card_suspended);
    card_commits++;
    return card_commit_result;
}
void pcsx_memcard_suspend(void)
{
    card_suspended = true;
    card_suspends++;
}
void pcsx_memcard_resume(bool changed)
{
    assert(card_suspended);
    card_suspended = false;
    card_resumes++;
    card_resume_changed = changed;
}
void p4_transfer_status(struct p4_transfer_status *status)
{
    memset(status, 0, sizeof(*status));
    status->card_changed = transfer_card_changed;
}

/* File Transfer: the exit and the change it reports; with wait_quit it
   polls until the console closes the menu. */
static enum p4_ui_exit transfer_exit = P4_UI_BACK;
static bool transfer_changed, transfer_wait_quit, transfer_recovery;
static unsigned transfers, restarts;

enum p4_ui_exit p4_transfer_ui_run(uint16_t *pixels, const uint16_t *frame, bool *game_changed,
        bool *unsettled)
{
    *unsettled = transfer_recovery;
    assert(pixels == menu.picture && frame == menu.saved && game_held && card_suspended);
    transfers++;
    *game_changed = transfer_changed;
    while (transfer_wait_quit && !p4_menu_screen_quit())
        vTaskDelay(16);
    return transfer_wait_quit ? P4_UI_QUIT : transfer_exit;
}

/* A restart leaves through restarted; one that cannot save returns. */
static jmp_buf restarted;
static bool restart_fails;

void p4_game_restart(void)
{
    restarts++;
    /* Nothing runs before the restart: the game stays held. */
    assert(game_held);
    if (!restart_fails)
        longjmp(restarted, 1);
}

static void open_wifi_page(void)
{
    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    go_to(ITEM_WIFI);
    press(PCSX_SERIAL_A);
    assert(menu.page == PAGE_WIFI && menu.depth == 2);
}

/* The value drawn on a Wi-Fi page row */
static bool value_at(int row, const char *text)
{
    return text_at(MENU_WIDE_RIGHT - p4_ui_text_width(text), MENU_LIST_Y + row * 16, text,
            P4_UI_COLOR_TEXT);
}

static void test_rows(void)
{
    static const enum item main_rows[] = {ITEM_RESUME, ITEM_SLOT, ITEM_SAVE, ITEM_LOAD,
        ITEM_RESET, ITEM_GAME_LIST, ITEM_TRANSFER, ITEM_SETTINGS};
    static const enum item settings_rows[] = {ITEM_FRAME_RATE, ITEM_VOLUME, ITEM_MUTE,
        ITEM_STALLS, ITEM_INTERLACE, ITEM_WIFI};
    static const enum item wifi_rows[] = {ITEM_WIFI_NETWORK, ITEM_WIFI_PASSWORD,
        ITEM_WIFI_CONNECT, ITEM_WIFI_FORGET};

    open();
    assert(menu.rows == 8 && !memcmp(menu.items, main_rows, sizeof(main_rows)));
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    assert(menu.rows == 6 && !memcmp(menu.items, settings_rows, sizeof(settings_rows)));
    assert(text_at(MENU_WIDE_RIGHT - 7, MENU_LIST_Y + 3 * 16, ">", P4_UI_COLOR_TEXT));
    go_to(ITEM_WIFI);
    press(PCSX_SERIAL_A);
    assert(menu.rows == 4 && !memcmp(menu.items, wifi_rows, sizeof(wifi_rows)));
    assert(text_at(MENU_TEXT_X, MENU_TITLE_Y + 16, "Settings > Wi-Fi", P4_UI_COLOR_DIM));
    assert(value_at(0, "(none)") && value_at(1, "(none)"));
    /* Without a saved network nothing starts. */
    assert(waiting(NULL) < 0 && !wifi_opens);
    p4_menu_status();
    assert(!strcmp(last_log, "Menu open, page=Settings > Wi-Fi item=Network slot=0"));

    /* A long name ends in "..." before the row's name. */
    memset(wifi.ssid, 'n', 32);
    wifi.ssid[32] = '\0';
    redraw();
    char cut[30];
    memset(cut, 'n', 26);
    strcpy(cut + 26, "...");
    assert(text_at(MENU_WIDE_RIGHT - 29 * 7, MENU_LIST_Y, cut, P4_UI_COLOR_TEXT));
    wifi.ssid[0] = '\0';

    /* Connect needs a network. */
    go_to(ITEM_WIFI_CONNECT);
    press(PCSX_SERIAL_A);
    run_screen();
    assert(!strcmp(menu.message, "Choose a network first") && waiting(NULL) < 0);
    p4_menu_close();
    assert(!menu.open && wifi_closes == 0);
}

static void test_choose_and_connect(void)
{
    open_wifi_page();
    /* The list starts Wi-Fi; Down and A choose the second network. */
    press(PCSX_SERIAL_A);
    tap(PCSX_SERIAL_DOWN);
    tap(PCSX_SERIAL_A);
    run_screen();
    assert(wifi_opens == 1 && scans == 1 && wifi_on && !strcmp(wifi.ssid, "Cafe"));
    assert(menu.page == PAGE_WIFI && !menu.message[0] && value_at(0, "Cafe"));
    /* The password from the keyboard; Start ends it while still held. */
    go_to(ITEM_WIFI_PASSWORD);
    press(PCSX_SERIAL_A);
    tap(PCSX_SERIAL_A);
    step(STEP_INPUT, PCSX_SERIAL_START);
    run_screen();
    assert(!strcmp(wifi.password, "q") && value_at(1, "********"));
    /* The held Start is no press on the page. */
    assert(menu.held == PCSX_SERIAL_START);
    assert(p4_menu_input(PCSX_SERIAL_START) && menu.page == PAGE_WIFI);
    p4_menu_input(0);

    /* Connect: the join runs in its task; the menu shows the result. */
    give_psk = true;
    go_to(ITEM_WIFI_CONNECT);
    press(PCSX_SERIAL_A);
    run_screen();
    assert(!strcmp(menu.message, "Connecting...") && value_at(2, "..."));
    run_task("pcsx_wifi");
    assert(!strcmp(used_ssid, "Cafe") && !strcmp(used_password, "q"));
    p4_menu_tick();
    assert(!strcmp(menu.message, "Connected, IPv4 192.168.1.9") && value_at(2, "192.168.1.9"));
    /* A WPA2 password is kept as its key only. */
    assert(wifi_writes == 1 && !strcmp(stored.ssid, "Cafe") && !stored.password[0]);
    assert(holds == 1 && releases == 1 && !game_held);
    assert(!strcmp(stored.psk, PSK) && !strcmp(wifi.psk, PSK) && !wifi_psk[0]);

    /* Leaving the page stops Wi-Fi; coming back joins the saved network. */
    press(PCSX_SERIAL_B);
    assert(menu.page == PAGE_SETTINGS && wifi_closes == 1 && !wifi_on);
    connect_result = ESP_ERR_INVALID_ARG;
    press(PCSX_SERIAL_A);
    assert(menu.page == PAGE_WIFI && !strcmp(menu.message, "Starting Wi-Fi, connecting..."));
    run_task("pcsx_wifi");
    assert(wifi_opens == 2 && !strcmp(used_password, PSK));
    p4_menu_tick();
    assert(!strcmp(menu.message, "Not connected: check the password"));
    assert(value_at(2, "Refused") && wifi_writes == 1);
    static const struct
    {
        esp_err_t result;
        const char *status, *message;
    } failures[] = {
        {ESP_ERR_NOT_FOUND, "Not found", "Network not found"},
        {ESP_ERR_TIMEOUT, "No answer", "Not connected: no answer"},
        {ESP_FAIL, "Failed", "Not connected"},
    };
    for (int i = 0; i < 3; i++)
    {
        connect_result = failures[i].result;
        go_to(ITEM_WIFI_CONNECT);
        press(PCSX_SERIAL_A);
        run_screen();
        run_task("pcsx_wifi");
        p4_menu_tick();
        assert(!strcmp(menu.message, failures[i].message) && value_at(2, failures[i].status));
    }
    connect_result = ESP_OK;

    /* While a join runs, other actions wait; Back waits for it to end. */
    go_to(ITEM_WIFI_CONNECT);
    press(PCSX_SERIAL_A);
    run_screen();
    go_to(ITEM_WIFI_NETWORK);
    press(PCSX_SERIAL_A);
    run_screen();
    assert(!strcmp(menu.message, "Connecting, please wait") && waiting(NULL) >= 0);
    unsigned cancels = wifi_cancels;
    press(PCSX_SERIAL_B);
    assert(waiting(NULL) < 0 && wifi_cancels > cancels && atomic_load(&wifi_job) == WIFI_IDLE);
    assert(menu.page == PAGE_SETTINGS && !wifi_on);

    /* Forget clears and saves at once. */
    press(PCSX_SERIAL_A);
    run_task("pcsx_wifi");
    p4_menu_tick();
    assert(wifi_on);
    go_to(ITEM_WIFI_FORGET);
    press(PCSX_SERIAL_A);
    run_screen();
    assert(!wifi_on && !stored.ssid[0] && !stored.psk[0] && value_at(0, "(none)"));
    /* Without the hold nothing is written. */
    hold_busy = true;
    stored.ssid[0] = 'x';
    go_to(ITEM_WIFI_FORGET);
    press(PCSX_SERIAL_A);
    run_screen();
    assert(!strcmp(menu.message, "Not saved") && stored.ssid[0] == 'x');
    hold_busy = false;
    stored.ssid[0] = '\0';
    p4_menu_close();
    assert(!game_held && holds == releases);
}

static void test_home_and_close(void)
{
    unsigned closes0 = closes;

    /* Home on the list leaves the menu and restores the game. */
    open_wifi_page();
    press(PCSX_SERIAL_A);
    step(STEP_HOME, 0);
    run_screen();
    assert(!menu.open && running && closes == closes0 + 1 && !wifi_on);

    /* Home during the scan is not lost to the list's first read; also not
       during a rescan, or when the keyboard starts. */
    open_wifi_page();
    press(PCSX_SERIAL_A);
    home_in_scan = true;
    run_screen();
    home_in_scan = false;
    assert(!menu.open && running && !wifi_on);
    open_wifi_page();
    press(PCSX_SERIAL_A);
    tap(PCSX_SERIAL_Y);
    home_in_scan = true;
    run_screen();
    home_in_scan = false;
    assert(!menu.open && scans >= 2);
    open_wifi_page();
    go_to(ITEM_WIFI_PASSWORD);
    press(PCSX_SERIAL_A);
    assert(p4_menu_toggle(0));
    run_screen();
    assert(!menu.open && running);

    /* Input goes to the screen; held buttons are released after a pause. */
    open_wifi_page();
    go_to(ITEM_WIFI_PASSWORD);
    press(PCSX_SERIAL_A);
    assert(screen_running() && waiting(NULL) >= 0);
    assert(p4_menu_input(PCSX_SERIAL_UP) && atomic_load(&screen.held) == PCSX_SERIAL_UP);
    assert(menu.page == PAGE_WIFI && menu.cursor == 1);
    now_us += PCSX_SERIAL_HOLD_US + 1;
    p4_menu_tick();
    assert(atomic_load(&screen.held) == 0);
    /* The console closes the menu: the screen ends first, the game stays
       stopped. */
    char before[sizeof(wifi.password)];
    strcpy(before, wifi.password);
    p4_menu_close();
    assert(!menu.open && !running && !screen_running() && !strcmp(wifi.password, before));

    /* No task: the page says so. */
    open_wifi_page();
    task_fails = true;
    press(PCSX_SERIAL_A);
    task_fails = false;
    assert(!screen_running() && !strcmp(menu.message, "Not enough memory"));
    p4_menu_close();
}

/* The memory card around File Transfer */
static void test_transfer_card(void)
{
    /* test_transfer ended in a restart with the game held. */
    atomic_store(&screen.state, SCREEN_IDLE);
    pcsx_control_release();
    card_held = false;
    p4_menu_close();
    unsigned runs = transfers, commits = card_commits, held0 = holds;
    unsigned suspends = card_suspends, resumes = card_resumes;

    /* A card that cannot be stored: no transfer, the hold ends. */
    open();
    go_to(ITEM_TRANSFER);
    card_commit_result = ESP_FAIL;
    press(PCSX_SERIAL_A);
    run_screen();
    card_commit_result = ESP_OK;
    assert(transfers == runs && card_commits == commits + 1 && card_suspends == suspends);
    assert(!strcmp(menu.message, "Memory card not saved") && menu.open);
    assert(holds == held0 + 1 && !game_held && !card_suspended);
    /* Stored, suspended while the server runs, resumed unchanged. */
    press(PCSX_SERIAL_A);
    run_screen();
    assert(transfers == runs + 1 && card_commits == commits + 2);
    assert(card_suspends == suspends + 1 && card_resumes == resumes + 1 && !card_resume_changed);
    assert(!card_suspended && !game_held);
    /* A replaced card resumes as changed; the game restarts. */
    transfer_changed = transfer_card_changed = true;
    press(PCSX_SERIAL_A);
    if (!setjmp(restarted))
    {
        run_screen();
        assert(0);
    }
    assert(card_resumes == resumes + 2 && card_resume_changed && game_held);
    atomic_store(&screen.state, SCREEN_IDLE);
    pcsx_control_release();
    transfer_changed = transfer_card_changed = false;
    /* Unsettled: the card stays suspended with the game held; the next
       session stores nothing first and resumes once settled. */
    transfer_recovery = true;
    press(PCSX_SERIAL_A);
    run_screen();
    assert(card_suspended && card_resumes == resumes + 2 && card_held && game_held);
    commits = card_commits;
    transfer_recovery = false;
    press(PCSX_SERIAL_A);
    if (!setjmp(restarted))
    {
        run_screen();
        assert(0);
    }
    assert(card_commits == commits && card_resumes == resumes + 3 && !card_suspended);
    atomic_store(&screen.state, SCREEN_IDLE);
    pcsx_control_release();
    card_held = false;
    p4_menu_close();
}

static void test_transfer(void)
{
    /* Back: the hold ends, and the menu reads the game folders again. */
    open();
    go_to(ITEM_TRANSFER);
    unsigned reads = folder_reads, held0 = holds;
    press(PCSX_SERIAL_A);
    folder_count = 4;
    run_screen();
    assert(transfers == 1 && folder_reads == reads + 1 && menu.game_count == 4);
    assert(menu.open && item() == ITEM_TRANSFER && !restarts);
    assert(holds == held0 + 1 && !game_held);
    folder_count = 3;
    /* Without the hold nothing starts. */
    hold_busy = true;
    press(PCSX_SERIAL_A);
    run_screen();
    assert(transfers == 1 && !strcmp(menu.message, "Busy") && menu.open);
    hold_busy = false;
    /* Home leaves the menu after the hold ends. */
    transfer_exit = P4_UI_RESUME;
    press(PCSX_SERIAL_A);
    run_screen();
    assert(!menu.open && running && !restarts && !game_held);

    /* A changed file of the game restarts it, still held. */
    open();
    go_to(ITEM_TRANSFER);
    transfer_exit = P4_UI_BACK;
    transfer_changed = true;
    press(PCSX_SERIAL_A);
    if (!setjmp(restarted))
    {
        run_screen();
        assert(0);
    }
    assert(restarts == 1 && game_held);
    /* The test goes on from the restart: end that screen by hand. */
    atomic_store(&screen.state, SCREEN_IDLE);
    pcsx_control_release();
    /* Also when the console closes the menu */
    transfer_wait_quit = true;
    press(PCSX_SERIAL_A);
    if (!setjmp(restarted))
    {
        p4_menu_close();
        assert(0);
    }
    assert(restarts == 2 && game_held);
    atomic_store(&screen.state, SCREEN_IDLE);
    pcsx_control_release();
    transfer_wait_quit = false;
    p4_menu_close();

    /* A restart that fails keeps the game held and says so; the next
       session tries again. */
    open();
    go_to(ITEM_TRANSFER);
    restart_fails = true;
    press(PCSX_SERIAL_A);
    run_screen();
    assert(restarts == 3 && game_held && card_held);
    assert(!strcmp(menu.message, "Cannot restart: restart the board"));
    transfer_changed = false;
    unsigned held1 = holds;
    press(PCSX_SERIAL_A);
    run_screen();
    assert(restarts == 4 && holds == held1 && game_held);
    restart_fails = false;
    press(PCSX_SERIAL_A);
    if (!setjmp(restarted))
    {
        run_screen();
        assert(0);
    }
    assert(restarts == 5);
    atomic_store(&screen.state, SCREEN_IDLE);
    pcsx_control_release();
    card_held = false;
    p4_menu_close();

    /* A card not settled keeps the game held, without a restart,
       until a later session ends with nothing pending: then it restarts. */
    open();
    go_to(ITEM_TRANSFER);
    transfer_recovery = true;
    press(PCSX_SERIAL_A);
    run_screen();
    assert(restarts == 5 && game_held && card_held && menu.open);
    assert(!strcmp(menu.message, "Card not settled: restart the board"));
    unsigned held2 = holds;
    press(PCSX_SERIAL_A);
    run_screen();
    assert(restarts == 5 && holds == held2 && game_held);
    transfer_recovery = false;
    press(PCSX_SERIAL_A);
    if (!setjmp(restarted))
    {
        run_screen();
        assert(0);
    }
    assert(restarts == 6 && game_held);
}

static void test_status_and_game_change(void)
{
    open_wifi_page();
    go_to(ITEM_WIFI_PASSWORD);
    press(PCSX_SERIAL_A);
    assert(p4_menu_screen_active());
    p4_menu_status();
    assert(!strcmp(last_log, "Menu open, screen=Password"));
    p4_menu_close();
    assert(!p4_menu_screen_active());
}

#if CONFIG_PCSX_P4_VIRTUAL_PAD
extern uint32_t *mock_menu_layer;
extern uint16_t *mock_menu_background;
static uint32_t pad_layer[PICTURE_PIXELS];
static uint16_t pad_background[PICTURE_PIXELS];

/* Background = the dimmed screen; the layer is empty outside the panel and
   over it gives the shown picture within 2 steps per channel. */
static void check_pad_layers(void)
{
    pad_checks++;
    for (int i = 0; i < PICTURE_PIXELS; i++)
    {
        int x = i % 320, y = i / 320;
        unsigned alpha = pad_layer[i] >> 24;
        assert(pad_background[i] == ((menu.saved[i] >> 1) & 0x7bef));
        if (x < P4_UI_PANEL_X || x >= P4_UI_PANEL_X + P4_UI_PANEL_W
                || y < P4_UI_PANEL_Y || y >= P4_UI_PANEL_Y + P4_UI_PANEL_H)
            assert(!pad_layer[i]);
        for (int shift = 0; shift < 3; shift++)
        {
            static const int bits[3] = {5, 6, 5}, at[3] = {0, 5, 11};
            int max = (1 << bits[shift]) - 1;
            int below = pad_background[i] >> at[shift] & max;
            int want = shown[i] >> at[shift] & max;
            int color = pad_layer[i] >> (8 * shift) & 255;
            int got = (color * (int)alpha * max / 255 + below * 255 * (255 - (int)alpha) / 255
                    + 127) / 255;
            assert(got - want <= 2 && want - got <= 2);
        }
    }
}

/* The keyboard and the network list over a Wi-Fi page drawn in the layer */
static void test_pad_layers(void)
{
    /* The transfer test ends at a restart: end that screen by hand. */
    atomic_store(&screen.state, SCREEN_IDLE);
    if (game_held)
        pcsx_control_release();
    card_held = false;
    p4_menu_close();
    mock_menu_layer = pad_layer;
    mock_menu_background = pad_background;
    open_wifi_page();
    for (int i = 0; i < PICTURE_PIXELS; i++)
        menu.saved[i] = (uint16_t)(i * 37);
    redraw();
    check_pad_layers();
    go_to(ITEM_WIFI_PASSWORD);
    press(PCSX_SERIAL_A);
    tap(PCSX_SERIAL_A);
    tap(PCSX_SERIAL_SELECT);
    pad_check = true;
    pad_checks = 0;
    run_screen();
    assert(pad_checks >= 3);
    go_to(ITEM_WIFI_NETWORK);
    press(PCSX_SERIAL_A);
    tap(PCSX_SERIAL_DOWN);
    tap(PCSX_SERIAL_B);
    pad_checks = 0;
    run_screen();
    assert(pad_checks >= 3);
    pad_check = false;
    /* Back on the page, the layer holds the page again. */
    check_pad_layers();
    p4_menu_close();
    mock_menu_layer = NULL;
    mock_menu_background = NULL;
}
#else
static void check_pad_layers(void)
{
    pad_checks++;
}
#endif

int main(void)
{
    test_rows();
    test_choose_and_connect();
    test_home_and_close();
    test_status_and_game_change();
    test_transfer();
    test_transfer_card();
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    test_pad_layers();
    printf("PASS with layers\n");
#endif
    assert(waiting(NULL) < 0 && task_creates);
    printf("PASS\n");
    return 0;
}
