/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_menu.c with Bluetooth on, on the fakes of
   menu_test.c and a fake p4_bt: the Settings row, the Bluetooth page and its
   values, the messages for each state, actions and their addresses, the
   Forget confirm with its cancel and timeout, and the search stopped when
   the page or the menu closes. */

#define MENU_TEST_NO_MAIN
#include "menu_test.c"

static struct p4_bt_info bt_fake;
static enum p4_bt_action bt_last_action;
static uint8_t bt_last_address[6];
static unsigned bt_requests, bt_stops;
static bool bt_busy;

void p4_bt_stop_search(void)
{
    bt_stops++;
}

void p4_bt_get_info(struct p4_bt_info *info)
{
    *info = bt_fake;
}

bool p4_bt_request(enum p4_bt_action action, const uint8_t address[6])
{
    if (bt_busy)
        return false;
    bt_requests++;
    bt_last_action = action;
    memset(bt_last_address, 0, 6);
    if (address)
        memcpy(bt_last_address, address, 6);
    return true;
}

static void bt_device(unsigned i, uint8_t last, enum p4_bt_pad pad, const char *name,
        bool paired)
{
    struct p4_bt_device *device = &bt_fake.devices[i];

    memset(device, 0, sizeof(*device));
    device->address[5] = last;
    device->pad = pad;
    device->paired = paired;
    device->found = !paired;
    snprintf(device->name, sizeof(device->name), "%s", name);
}

/* The y of the cursor's row */
static int menu_row_y(void)
{
    return list_y() + (menu.cursor - menu.top) * P4_UI_LINE;
}

static bool footer(const char *text)
{
    return !strcmp(menu.message, text);
}

/* Lets the page read the fake again. */
static void bt_wait(void)
{
    now_us += 200000;
    p4_menu_tick();
}

static void open_bt(void)
{
    open();
    go_to(ITEM_SETTINGS);
    press(PCSX_SERIAL_A);
    go_to(ITEM_BT);
    press(PCSX_SERIAL_A);
    assert(menu.page == PAGE_BT && item() == ITEM_BT_STATUS);
}

static void test_absent(void)
{
    bt_fake = (struct p4_bt_info){.state = P4_BT_ABSENT};
    open_bt();
    assert(menu.rows == 9);
    assert(text_at(MENU_TEXT_X, MENU_TITLE_Y + 16, "Settings > Bluetooth", P4_UI_COLOR_DIM));
    assert(footer("Connect a USB Bluetooth adapter"));
    assert(text_at(MENU_WIDE_RIGHT - 10 * 7, menu_row_y(), "No adapter", P4_UI_COLOR_TEXT));
    go_to(ITEM_BT_SEARCH);
    press(PCSX_SERIAL_A);
    assert(footer("Bluetooth adapter is not ready") && !bt_requests);
    /* An adapter comes up while the page is open. */
    bt_fake.state = P4_BT_IDLE;
    bt_wait();
    assert(bt.state == P4_BT_IDLE);
    assert(text_at(MENU_WIDE_RIGHT - 5 * 7, list_y(), "Ready", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_A);
    assert(bt_requests == 1 && bt_last_action == P4_BT_SEARCH && footer("Working..."));
    bt_fake.state = P4_BT_SEARCHING;
    bt_wait();
    assert(footer("Share/Create + PS, then select a pad"));
    /* Leaving the page stops the search. */
    bt_stops = 0;
    press(PCSX_SERIAL_B);
    assert(menu.page == PAGE_SETTINGS && bt_requests == 1 && bt_stops == 1);
    /* Also a search still queued (the info says Ready), and with the
       request slot busy. */
    bt_fake.state = P4_BT_IDLE;
    press(PCSX_SERIAL_A);
    assert(menu.page == PAGE_BT);
    go_to(ITEM_BT_SEARCH);
    press(PCSX_SERIAL_A);
    assert(bt_requests == 2 && bt_last_action == P4_BT_SEARCH);
    press(PCSX_SERIAL_B);
    assert(menu.page == PAGE_SETTINGS && bt_stops == 2);
    bt_busy = true;
    press(PCSX_SERIAL_A);
    press(PCSX_SERIAL_B);
    assert(bt_stops == 3);
    bt_busy = false;
    p4_menu_close();
    bt_requests = 0;
}

static void test_devices(void)
{
    bt_fake = (struct p4_bt_info){.state = P4_BT_SEARCHING, .count = 2};
    bt_device(0, 0x11, P4_BT_PAD_DS4, "Wireless Ctrl", true);
    bt_device(1, 0x22, P4_BT_PAD_HID, "Pro Pad", false);
    memcpy(bt_fake.active, bt_fake.devices[1].address, 6);
    open_bt();
    /* The page starts on the active pad. */
    assert(bt_selected == 1);
    go_to(ITEM_BT_DEVICE);
    assert(text_at(MENU_WIDE_RIGHT - 15 * 7, menu_row_y(), "< 2/2 Pro Pad >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_RIGHT);
    assert(bt_selected == 0);
    assert(text_at(MENU_WIDE_RIGHT - 12 * 7, menu_row_y(), "< 1/2 DS4* >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_DOWN);
    assert(item() == ITEM_BT_ADDRESS);
    assert(text_at(MENU_WIDE_RIGHT - 17 * 7, menu_row_y(), "00:00:00:00:00:11",
            P4_UI_COLOR_TEXT));
    /* The search ends with pads found. */
    bt_fake.state = P4_BT_IDLE;
    bt_wait();
    assert(footer("Select a pad, then Pair / Connect"));
    press(PCSX_SERIAL_DOWN);
    assert(item() == ITEM_BT_CONNECT);
    press(PCSX_SERIAL_A);
    assert(bt_last_action == P4_BT_CONNECT && bt_last_address[5] == 0x11);
    bt_fake.state = P4_BT_CONNECTING;
    bt_wait();
    assert(footer("Connecting..."));
    press(PCSX_SERIAL_A);
    assert(footer("Disconnect the current controller first"));
    bt_fake.state = P4_BT_CONNECTED;
    bt_wait();
    assert(footer("Controller connected"));
    go_to(ITEM_BT_SEARCH);
    press(PCSX_SERIAL_A);
    assert(footer("Disconnect before searching"));
    go_to(ITEM_BT_DISCONNECT);
    press(PCSX_SERIAL_A);
    assert(bt_last_action == P4_BT_DISCONNECT);
    /* Auto Reconnect: Left/Right and A */
    go_to(ITEM_BT_AUTO);
    press(PCSX_SERIAL_RIGHT);
    assert(bt_last_action == P4_BT_AUTO_ON);
    bt_fake.auto_connect = true;
    bt_wait();
    assert(text_at(MENU_WIDE_RIGHT - 6 * 7, menu_row_y(), "< On >", P4_UI_COLOR_TEXT));
    press(PCSX_SERIAL_A);
    assert(bt_last_action == P4_BT_AUTO_OFF);
    bt_busy = true;
    press(PCSX_SERIAL_A);
    assert(footer("Bluetooth is busy. Try again"));
    bt_busy = false;
    p4_menu_close();
}

static void test_forget(void)
{
    bt_fake = (struct p4_bt_info){.state = P4_BT_IDLE, .count = 1};
    bt_device(0, 0x33, P4_BT_PAD_DS5, "", true);
    open_bt();
    go_to(ITEM_BT_FORGET);
    unsigned requests = bt_requests;
    press(PCSX_SERIAL_A);
    assert(footer("A: Forget this pad?  B: Cancel") && bt_requests == requests);
    /* B cancels the confirm and stays on the page. */
    press(PCSX_SERIAL_B);
    assert(footer("Canceled") && menu.page == PAGE_BT && bt_confirm < 0);
    press(PCSX_SERIAL_A);
    press(PCSX_SERIAL_A);
    assert(bt_requests == requests + 1 && bt_last_action == P4_BT_FORGET
            && bt_last_address[5] == 0x33);
    /* An unanswered confirm ends after 5 s. */
    go_to(ITEM_BT_FORGET_ALL);
    press(PCSX_SERIAL_A);
    assert(footer("A: Forget all pads?  B: Cancel") && bt_confirm == ITEM_BT_FORGET_ALL);
    now_us += 5000000;
    p4_menu_tick();
    assert(bt_confirm < 0);
    /* A second A after the deadline, before the page reads again, asks
       again. */
    press(PCSX_SERIAL_A);
    assert(bt_confirm == ITEM_BT_FORGET_ALL);
    now_us += 4990000;
    p4_menu_tick();
    assert(bt_confirm == ITEM_BT_FORGET_ALL);
    now_us += 20000;
    press(PCSX_SERIAL_A);
    assert(bt_confirm == ITEM_BT_FORGET_ALL && bt_requests == requests + 1);
    assert(footer("A: Forget all pads?  B: Cancel"));
    press(PCSX_SERIAL_B);
    press(PCSX_SERIAL_A);
    assert(bt_confirm == ITEM_BT_FORGET_ALL && bt_requests == requests + 1);
    press(PCSX_SERIAL_A);
    assert(bt_last_action == P4_BT_FORGET_ALL);
    /* An error shows on the page. */
    bt_fake.error = P4_BT_STORAGE_FAILED;
    bt_wait();
    assert(footer("Could not save Bluetooth settings"));
    /* The menu closed during a search stops it. */
    bt_fake = (struct p4_bt_info){.state = P4_BT_SEARCHING};
    bt_wait();
    unsigned stops = bt_stops;
    assert(p4_menu_toggle(0) && !menu.open);
    assert(bt_stops == stops + 1);
}

int main(void)
{
    test_absent();
    test_devices();
    test_forget();
    printf("PASS bluetooth\n");
    return 0;
}
