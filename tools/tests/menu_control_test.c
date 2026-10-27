/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The menu with the real request queue and console parser; the test runs
   the frontend's completion steps in a chosen order. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pcsx_control.c"
#include "pcsx_serial.c"
#include "p4_board.h"

static EventBits_t bits;

EventGroupHandle_t xEventGroupCreate(void)
{
    return &bits;
}

EventBits_t xEventGroupGetBits(EventGroupHandle_t group)
{
    return *group;
}

EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t set)
{
    return *group |= set;
}

EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t clear)
{
    return *group &= ~clear;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t wait, int clear, int all,
        unsigned ticks)
{
    assert(!"no wait");
    return 0;
}

uint32_t pcsx_profile_frame_count(void)
{
    return 0;
}

void pcsx_profile_interrupted(void)
{
}

bool pcsx_profile_quiet(void)
{
    return false;
}

int64_t esp_timer_get_time(void)
{
    return 0;
}

void mock_log(const char *format, ...)
{
}

void *heap_caps_malloc(size_t size, unsigned caps)
{
    return malloc(size);
}

void heap_caps_free(void *p)
{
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

bool p4_audio_state(bool *on, const char **stretch)
{
    return false;
}

int p4_game_folders(char (*names)[P4_GAME_NAME], int max)
{
    return 0;
}

const char *p4_game_path(void)
{
    return "/sdcard/roms/Game/Game.cue";
}

/* Every slot holds a state. */
long p4_state_size(unsigned slot)
{
    return 1000;
}

void p4_game_change(const char *folder, void (*notice)(const char *message))
{
}

/* No pictures */
size_t p4_state_picture_bytes(void)
{
    return 16;
}

const uint8_t *p4_state_picture(unsigned slot, uint8_t *work)
{
    return NULL;
}

bool p4_sd_ready(void)
{
    return true;
}

void pcsx_profile_disturb(enum pcsx_profile_disturbance event)
{
}

unsigned p4_board_interlace_modes(void)
{
    return 1u << PCSX_INTERLACE_DISCARD | 1u << PCSX_INTERLACE_BOB;
}

void pcsx_board_panel_info(struct pcsx_panel *panel)
{
    *panel = (struct pcsx_panel){.width = 320, .height = 240};
}

bool p4_setting_get(const char *key, char *value, size_t size)
{
    return false;
}

bool p4_setting_set(const char *key, const char *value)
{
    return true;
}

esp_err_t p4_lcd_menu_open(uint16_t *saved)
{
    memset(saved, 0, 320 * 240 * 2);
    return ESP_OK;
}

esp_err_t p4_lcd_menu_present(const uint16_t *picture)
{
    return ESP_OK;
}

void p4_lcd_menu_close(const uint16_t *saved)
{
}

/* The frontend finishes the queued save or load. */
static void complete_current(esp_err_t result)
{
    uint32_t request = __atomic_load_n(&state_request, __ATOMIC_ACQUIRE);

    assert(request && (request & REQUEST_KIND & ~KEEP_RESULT) < RESET_REQUEST);
    xEventGroupClearBits(control, STATE_REQUESTED);
    finish(request >> TICKET_SHIFT, result, request & KEEP_RESULT);
    __atomic_store_n(&state_request, 0, __ATOMIC_RELEASE);
}

/* A console request that the frontend finishes inside the menu's request
   call, just before the menu's request is queued. */
static bool finish_prior;

static uint32_t menu_request(bool load, unsigned slot, bool keep)
{
    if (finish_prior)
    {
        finish_prior = false;
        complete_current(ESP_OK);
    }
    return pcsx_control_request_state(load, slot, keep);
}

#define pcsx_control_request_state menu_request
#include "p4_menu.c"
#undef pcsx_control_request_state

/* Opens the menu and loads slot 0. */
static void menu_load(void)
{
    assert(p4_menu_toggle(0));
    for (int i = 0; i < 3; i++)
    {
        assert(p4_menu_input(PCSX_SERIAL_DOWN));
        p4_menu_input(0);
    }
    assert(menu.items[menu.cursor] == ITEM_LOAD);
    assert(p4_menu_input(PCSX_SERIAL_A));
    p4_menu_input(0);
    assert(menu.pending == PENDING_LOAD);
}

/* Each text "load" is queued and fails before the next line. */
static void console_line(void *context, const char *line)
{
    assert(!strcmp(line, "load"));
    assert(pcsx_control_request_state(true, 0, false));
    complete_current(-1);
}

int main(int argc, char **argv)
{
    int order = argc == 2 ? atoi(argv[1]) : 0;

    assert(pcsx_control_init() == ESP_OK);
    if (order == 1)
    {
        /* A console save finishes as the menu queues its load. */
        assert(pcsx_control_request_state(false, 0, false));
        finish_prior = true;
    }
    menu_load();
    p4_menu_tick();
    assert(menu.pending == PENDING_LOAD && !pcsx_control_running());
    if (order == 1)
    {
        complete_current(ESP_OK);
        p4_menu_tick();
        assert(!menu.open && pcsx_control_running());
        puts("menu control 1 OK");
        return 0;
    }
    complete_current(-1);
    if (order == 2)
    {
        /* A console save finishes after the failed menu load. */
        assert(pcsx_control_request_state(false, 9, false));
        complete_current(ESP_OK);
        p4_menu_tick();
        assert(menu.open && menu.pending == PENDING_NONE && !pcsx_control_running());
        assert(!strcmp(menu.message, "Load slot 0 failed"));
        puts("menu control 2 OK");
        return 0;
    }
    /* Four console loads in one read finish before the next poll. */
    struct pcsx_serial_parser parser;
    const struct pcsx_serial_handler handler = {.line = console_line};
    const char chunk[] = "load\nload\nload\nload\n";

    pcsx_serial_parser_init(&parser);
    pcsx_serial_parse(&parser, (const uint8_t *)chunk, sizeof(chunk) - 1, &handler);
    p4_menu_tick();
    assert(menu.open && menu.pending == PENDING_NONE && !pcsx_control_running());
    assert(!strcmp(menu.message, "Load slot 0 failed"));
    puts("menu control 3 OK");
    return 0;
}
