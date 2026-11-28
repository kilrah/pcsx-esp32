/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The search stop of components/p4_usb_pad/p4_bt_pad.c against its command
   slot and the search's completion event: request, stop, command, connect,
   the BT_SCAN_DONE branch of bt_handle() and bt_profile_poll(), taken from
   the source by test_usb_pad.py. A stop before the deferred connection
   starts cancels it: with the stop before the poll, with the completion
   queued or one poll later, with the stop during the event loop, and with
   the connection still queued. A connection after the stop is kept. */

#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "p4_bt.h"
#include "p4_hid_gamepad.h"

typedef int esp_err_t;
typedef int QueueHandle_t;
typedef int SemaphoreHandle_t;
typedef int nvs_handle_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE -2
#define pdTRUE 1
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
/* Another core may call in right before a lock is taken. */
static void (*before_lock)(void);
static void lock_hook(void)
{
    void (*call)(void) = before_lock;

    before_lock = NULL;
    if (call)
        call();
}
#define portENTER_CRITICAL(x) lock_hook()
#define portEXIT_CRITICAL(x) ((void)0)

static int connects, cancels;
static int64_t esp_timer_get_time(void) { return 10000; }
static int esp_bt_hid_host_connect(const uint8_t *p) { (void)p; connects++; return ESP_OK; }
static int esp_bt_gap_cancel_discovery(void) { cancels++; return ESP_OK; }
/* The search start: its result, and a call from the other core during it */
#define ESP_BT_INQ_MODE_GENERAL_INQUIRY 0
static int start_result;
static void (*during_start)(void);
static int esp_bt_gap_start_discovery(int mode, int units, int responses)
{
    void (*call)(void) = during_start;

    (void)mode;
    (void)units;
    (void)responses;
    during_start = NULL;
    if (call)
        call();
    return start_result;
}
static int nvs_erase_key(int h, const char *k) { (void)h; (void)k; assert(0); return 0; }
static int nvs_set_u8(int h, const char *k, int v) { (void)h; (void)k; (void)v; assert(0); return 0; }
static int nvs_commit(int h) { (void)h; assert(0); return 0; }

/* Constants and types of p4_bt_pad.c */
#include "bt_types.inc"

static struct bt_pad *s_pad;
static unsigned s_stop_count;
static atomic_bool s_manual_hold, s_connected;
static atomic_int s_failure;
static struct bt_event queued;
static bool event_pending, stop_in_loop;

static int xQueueReceive(int q, struct bt_event *e, int ticks)
{
    (void)q;
    (void)ticks;
    if (!event_pending)
        return 0;
    /* The menu stops the search on the other core during the loop. */
    if (stop_in_loop)
        p4_bt_stop_search();
    *e = queued;
    event_pending = false;
    return pdTRUE;
}

static void bt_scan_mode(struct bt_pad *bt) { (void)bt; }
static void bt_disconnect(struct bt_pad *bt) { (void)bt; assert(0); }
static void bt_forget_all(struct bt_pad *bt) { (void)bt; assert(0); }
static void bt_remove_bond(struct bt_pad *bt, const uint8_t *p) { (void)bt; (void)p; assert(0); }
static void bt_storage(int r) { (void)r; assert(0); }
static void bt_save_peers(struct bt_pad *bt) { (void)bt; assert(0); }
static void bt_reject(struct bt_pad *bt, int e) { (void)bt; (void)e; assert(0); }

/* The functions of p4_bt_pad.c */
#include "bt_functions.inc"

static struct bt_pad bt;

static void reset(void)
{
    memset(&bt, 0, sizeof(bt));
    bt.working = true;
    bt.discovering = bt.searching = true;
    bt.view.count = 1;
    bt.view.devices[0] = (struct p4_bt_device){.paired = true, .pad = P4_BT_PAD_DS5};
    bt.view.devices[0].address[5] = 0x33;
    s_pad = &bt;
    s_stop_count = 0;
    before_lock = NULL;
    connects = cancels = 0;
    start_result = ESP_OK;
    during_start = NULL;
    event_pending = stop_in_loop = false;
    bt_publish(&bt);
}

/* Connect while searching: the connection waits for the search's end. */
static void connect_while_searching(void)
{
    reset();
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
    assert(bt_profile_poll() == ESP_OK);
    assert(bt.connect_after_search && !connects && cancels == 1);
}

static void stop_then_connect(void)
{
    p4_bt_stop_search();
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
}

static void connect_then_stop(void)
{
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
    p4_bt_stop_search();
}

static void connect_only(void)
{
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
}

/* A search requested while none runs, taken by the next poll */
static void start_search(void (*during)(void), int result)
{
    reset();
    bt.discovering = bt.searching = false;
    bt_publish(&bt);
    assert(p4_bt_request(P4_BT_SEARCH, NULL));
    during_start = during;
    start_result = result;
    assert(bt_profile_poll() == ESP_OK);
}

static void done(void)
{
    queued.type = BT_SCAN_DONE;
    event_pending = true;
}

int main(void)
{
    /* A queued search is dropped. */
    reset();
    bt.discovering = bt.searching = false;
    bt_publish(&bt);
    assert(p4_bt_request(P4_BT_SEARCH, NULL));
    p4_bt_stop_search();
    assert(bt_profile_poll() == ESP_OK);
    assert(!bt.command_pending && !bt.discovering && !connects);

    /* The stop is taken while the slot holds another request. */
    reset();
    assert(p4_bt_request(P4_BT_AUTO_OFF, NULL));
    p4_bt_stop_search();
    assert(bt_profile_poll() == ESP_OK);
    assert(cancels == 1 && !bt.command_pending && !connects);

    /* Without a stop the deferred connection starts at the end. */
    connect_while_searching();
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(connects == 1);

    /* Stop, then the end of the search in the same poll or the next one */
    connect_while_searching();
    p4_bt_stop_search();
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(!connects && !bt.connect_after_search && !bt.connecting);
    connect_while_searching();
    p4_bt_stop_search();
    assert(bt_profile_poll() == ESP_OK);
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(!connects && !bt.connecting);

    /* Stop during the event loop, before the end is handled */
    connect_while_searching();
    stop_in_loop = true;
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(!connects && !bt.connecting);

    /* A connection still queued while searching is dropped with the
       search; one requested after the stop is kept. */
    reset();
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
    p4_bt_stop_search();
    assert(bt_profile_poll() == ESP_OK);
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(!connects && !bt.connecting);
    reset();
    p4_bt_stop_search();
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
    assert(bt_profile_poll() == ESP_OK);
    assert(bt.connect_after_search && !connects);
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(connects == 1);

    /* Stop and a new connection on the other core right before the poll
       takes its snapshot: the new connection is kept. */
    reset();
    bt.target = false;
    before_lock = stop_then_connect;
    assert(bt_profile_poll() == ESP_OK);
    assert(bt_profile_poll() == ESP_OK);
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(connects == 1);

    /* The search started but the public state still says Ready: a
       connection from before the stop is dropped all the same. */
    reset();
    bt.discovering = false;
    bt_publish(&bt);
    bt.discovering = true;
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
    p4_bt_stop_search();
    assert(bt_profile_poll() == ESP_OK);
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(!connects && !bt.connecting);
    /* Taken before the stop: the stop cancels the waiting connection. */
    reset();
    bt.discovering = false;
    bt_publish(&bt);
    bt.discovering = true;
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
    assert(bt_profile_poll() == ESP_OK);
    assert(bt.connect_after_search);
    p4_bt_stop_search();
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(!connects && !bt.connecting);

    /* Connection queued during the search, stop, then the end of the
       search before the first poll: dropped. A connection queued after the
       stop, and one queued while no search runs, are made. */
    reset();
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
    p4_bt_stop_search();
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(!connects && !bt.connecting);
    reset();
    p4_bt_stop_search();
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(connects == 1);
    reset();
    bt.discovering = bt.searching = false;
    bt_publish(&bt);
    assert(p4_bt_request(P4_BT_CONNECT, bt.view.devices[0].address));
    p4_bt_stop_search();
    assert(bt_profile_poll() == ESP_OK);
    assert(connects == 1);

    /* Connect, then stop, on the other core while the search starts; the
       end of the search comes first: no connection. */
    start_search(connect_then_stop, ESP_OK);
    assert(bt.discovering && bt.command_pending);
    done();
    assert(bt_profile_poll() == ESP_OK);
    assert(!connects && !bt.connecting);
    /* A start that fails: the connection queued meanwhile is made. */
    start_search(connect_only, ESP_FAIL);
    assert(!bt.discovering && !bt.searching && bt.command_pending);
    p4_bt_stop_search();
    assert(bt_profile_poll() == ESP_OK);
    assert(connects == 1);

    puts("BT_STOP_ORDER PASS");
    return 0;
}
