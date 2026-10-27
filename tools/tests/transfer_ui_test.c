/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_transfer_ui.c with a scripted pad and fake Wi-Fi
   and server: the saved network or the access point, its name and password,
   B, Home and the console, and what the screen reports at its end (game
   files changed; the card not settled after a cut replace or a server that
   did not stop). The network task runs when it is created. */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "p4_transfer_ui.c"

#define PIXELS (320 * 240)

static uint16_t pixels[PIXELS];
static int64_t now_us = 1000000;
static uint32_t script[16];
static int script_length, script_at;
static bool home, quit;

void mock_log(const char *format, ...)
{
    (void)format;
}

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

BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t task, const char *name,
        uint32_t stack, void *arg, unsigned priority, TaskHandle_t *handle, int core, unsigned caps)
{
    assert(caps == MALLOC_CAP_SPIRAM && core == tskNO_AFFINITY);
    assert(!strcmp(name, "pcsx_transfer_net") && stack == 4096 && priority == 2);
    task(arg);
    return pdPASS;
}

void vTaskDeleteWithCaps(TaskHandle_t task)
{
    assert(!task);
}

uint32_t p4_menu_screen_input(void)
{
    uint32_t held = script_at < script_length ? script[script_at] : 0;

    if (home && script_at == script_length)
        held |= P4_MENU_INPUT_HOME;
    return held;
}

bool p4_menu_screen_quit(void)
{
    return quit && script_at == script_length;
}

static unsigned draws;
void p4_menu_screen_backdrop(uint16_t *pixels, const uint16_t *frame)
{
    p4_ui_backdrop(pixels, frame);
}

void p4_menu_screen_draw(const uint16_t *picture)
{
    assert(picture == pixels);
    draws++;
}

esp_err_t esp_efuse_mac_get_default(uint8_t *mac)
{
    static const uint8_t value[6] = {1, 2, 3, 4, 0x4d, 0xc7};

    memcpy(mac, value, 6);
    return ESP_OK;
}

uint32_t esp_random(void)
{
    static uint32_t n;

    return n++ * 7;
}

/* Wi-Fi */
static esp_err_t open_result, connect_result;
static unsigned opens, connects, aps, closes, cancels;
static char ap_ssid[33], ap_password[65], used_password[65];

esp_err_t p4_wifi_open(void)
{
    opens++;
    return open_result;
}

esp_err_t p4_wifi_connect(const char *ssid, const char *password, char *address, size_t size,
        char *psk, size_t psk_size)
{
    connects++;
    snprintf(used_password, sizeof(used_password), "%s", password);
    psk[0] = '\0';
    snprintf(address, size, "192.168.1.9");
    return connect_result;
}

esp_err_t p4_wifi_start_ap(const char *ssid, const char *password, char *address, size_t size)
{
    aps++;
    /* As the driver: no access point without an open radio */
    if (open_result != ESP_OK)
        return ESP_ERR_INVALID_STATE;
    snprintf(ap_ssid, sizeof(ap_ssid), "%s", ssid);
    snprintf(ap_password, sizeof(ap_password), "%s", password);
    snprintf(address, size, "192.168.4.1");
    return ESP_OK;
}

void p4_wifi_cancel(void)
{
    cancels++;
}

void p4_wifi_close(void)
{
    closes++;
}

/* The server and the settings */
static struct p4_transfer_status server;
static unsigned starts, stops;

esp_err_t p4_transfer_start(void)
{
    starts++;
    return ESP_OK;
}

esp_err_t p4_transfer_stop(void)
{
    stops++;
    return server.stop_failed ? ESP_FAIL : ESP_OK;
}

void p4_transfer_status(struct p4_transfer_status *status)
{
    *status = server;
}

static struct p4_settings_wifi saved;
void p4_settings_wifi(struct p4_settings_wifi *wifi)
{
    *wifi = saved;
}

/* Runs the screen to B (or to home or quit when set). */
static enum p4_ui_exit run(bool *changed, bool *unsettled)
{
    script_length = script_at = 0;
    /* Idle polls first: the screen draws. */
    for (int i = 0; i < 3; i++)
        script[script_length++] = 0;
    if (!home && !quit)
    {
        script[script_length++] = PCSX_SERIAL_B;
        script[script_length++] = 0;
    }
    return p4_transfer_ui_run(pixels, NULL, changed, unsettled);
}

int main(void)
{
    bool changed, unsettled;

    /* No saved network: an access point named after the chip */
    assert(run(&changed, &unsettled) == P4_UI_BACK && !changed && !unsettled);
    assert(opens == 1 && !connects && aps == 1 && starts == 1 && stops == 1 && closes == 1);
    assert(!strcmp(ap_ssid, "PCSX-4DC7") && strlen(ap_password) == 8);
    for (const char *c = ap_password; *c; c++)
        assert(strchr("abcdefghjkmnpqrstuvwxyz23456789", *c));
    assert(draws);

    /* The saved network, by its key */
    snprintf(saved.ssid, sizeof(saved.ssid), "Home");
    snprintf(saved.psk, sizeof(saved.psk), "%064d", 0);
    assert(run(&changed, &unsettled) == P4_UI_BACK);
    assert(connects == 1 && aps == 1 && starts == 2 && !strcmp(used_password, saved.psk));
    /* It does not answer: the access point */
    connect_result = ESP_ERR_TIMEOUT;
    assert(run(&changed, &unsettled) == P4_UI_BACK && aps == 2 && starts == 3);
    connect_result = ESP_OK;
    /* Wi-Fi does not start: no server */
    open_result = ESP_FAIL;
    assert(run(&changed, &unsettled) == P4_UI_BACK && aps == 3 && starts == 3 && stops == 4);
    open_result = ESP_OK;

    /* The end reports changed game files and a card that is not settled. */
    server.game_changed = true;
    assert(run(&changed, &unsettled) == P4_UI_BACK && changed && !unsettled);
    server.game_changed = false;
    server.recovery_pending = true;
    assert(run(&changed, &unsettled) == P4_UI_BACK && !changed && unsettled);
    server.recovery_pending = false;
    server.stop_failed = true;
    assert(run(&changed, &unsettled) == P4_UI_BACK && unsettled);
    server.stop_failed = false;
    assert(run(&changed, &unsettled) == P4_UI_BACK && !unsettled);

    /* Home and the console */
    home = true;
    assert(run(&changed, &unsettled) == P4_UI_RESUME);
    home = false;
    quit = true;
    assert(run(&changed, &unsettled) == P4_UI_QUIT);
    quit = false;
    assert(closes == stops);
    printf("PASS\n");
    return 0;
}
