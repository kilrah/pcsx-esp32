/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_nano_menu.h"
#include "pcsx_control.h"
#include "pcsx_profile.h"
#include "pcsx_serial_protocol.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

enum item
{
    ITEM_RESUME,
    ITEM_SLOT,
    ITEM_SAVE,
    ITEM_LOAD,
    ITEM_RESET,
    ITEMS
};

enum pending
{
    PENDING_NONE,
    PENDING_SAVE,
    PENDING_LOAD
};

struct menu
{
    bool open, was_running, failed;
    enum item item;
    unsigned slot;
    enum pending pending;
    /* Ticket and slot of the pending save or load. */
    uint32_t ticket;
    unsigned request_slot;
    char message[24];
};

static const char *TAG = "p4_nano";
static const char *const names[ITEMS] = {"Resume", "Slot", "Save", "Load", "Reset"};
/* Written by the console task only; the lock keeps the LCD task's copy whole. */
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static struct menu menu;
static uint32_t version;
/* Buttons of the last message, for presses. */
static uint16_t held;
static void (*redraw)(void);

static void update(const struct menu *next)
{
    portENTER_CRITICAL(&lock);
    menu = *next;
    __atomic_store_n(&version, version + 1, __ATOMIC_RELAXED);
    portEXIT_CRITICAL(&lock);
    if (redraw)
        redraw();
}

static void close_menu(bool restore)
{
    struct menu next = menu;

    next.open = false;
    next.pending = PENDING_NONE;
    update(&next);
    if (restore)
        pcsx_control_set_running(menu.was_running);
}

/* The message replaces the items until a button press. */
__attribute__((format(printf, 3, 4)))
static void show(struct menu *next, bool failed, const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vsnprintf(next->message, sizeof(next->message), format, args);
    va_end(args);
    next->failed = failed;
}

/* CROSS or START on the selected item. */
static void activate(struct menu *next)
{
    bool load = next->item == ITEM_LOAD;

    switch (next->item)
    {
    case ITEM_RESUME:
        close_menu(false);
        pcsx_control_set_running(true);
        return;
    case ITEM_SLOT:
        next->slot = (next->slot + 1) % 10;
        break;
    case ITEM_SAVE:
    case ITEM_LOAD:
        /* Preserve the result across later console requests. */
        next->ticket = pcsx_control_request_state(load, next->slot, true);
        if (!next->ticket)
        {
            show(next, true, "%s busy", names[next->item]);
            break;
        }
        next->pending = load ? PENDING_LOAD : PENDING_SAVE;
        next->request_slot = next->slot;
        show(next, false, "%s slot %u...", load ? "Loading" : "Saving", next->slot);
        break;
    case ITEM_RESET:
        if (!pcsx_control_request_reset())
        {
            show(next, true, "Reset busy");
            break;
        }
        /* The reset runs in the next frame. */
        close_menu(false);
        pcsx_control_set_running(true);
        return;
    default:
        break;
    }
    update(next);
}

bool p4_nano_menu_toggle(uint16_t buttons)
{
    struct menu next = {0};

    if (menu.open)
    {
        close_menu(true);
        return true;
    }
    /* Opening stops the game, which would interrupt the range. */
    if (pcsx_profile_quiet())
        return false;
    next.open = true;
    next.was_running = pcsx_control_running();
    next.slot = menu.slot;
    held = buttons;
    pcsx_control_set_running(false);
    update(&next);
    return true;
}

bool p4_nano_menu_input(uint16_t buttons)
{
    struct menu next = menu;
    uint16_t pressed = buttons & ~held;

    if (!menu.open)
        return false;
    held = buttons;
    if (pressed & PCSX_SERIAL_A)
    {
        close_menu(true);
        return true;
    }
    if ((pressed & (PCSX_SERIAL_B | PCSX_SERIAL_START)) && next.pending == PENDING_NONE)
    {
        activate(&next);
        return true;
    }
    if (pressed & PCSX_SERIAL_LEFT)
        next.item = (next.item + ITEMS - 1) % ITEMS;
    if (pressed & PCSX_SERIAL_RIGHT)
        next.item = (next.item + 1) % ITEMS;
    if (pressed & PCSX_SERIAL_UP)
        next.slot = (next.slot + 1) % 10;
    if (pressed & PCSX_SERIAL_DOWN)
        next.slot = (next.slot + 9) % 10;
    if (pressed && next.pending == PENDING_NONE)
        next.message[0] = '\0';
    if (memcmp(&next, &menu, sizeof(next)))
        update(&next);
    return true;
}

void p4_nano_menu_close(void)
{
    if (menu.open)
        close_menu(false);
}

bool p4_nano_menu_pending(void)
{
    return menu.open && menu.pending != PENDING_NONE;
}

void p4_nano_menu_poll(void)
{
    struct menu next = menu;
    esp_err_t result;

    /* Accept only this menu request's result. */
    if (!p4_nano_menu_pending() || !pcsx_control_result(menu.ticket, &result))
        return;
    if (menu.pending == PENDING_LOAD && result == ESP_OK)
    {
        close_menu(false);
        pcsx_control_set_running(true);
        return;
    }
    next.pending = PENDING_NONE;
    if (result == ESP_OK)
        show(&next, false, "Saved slot %u", next.request_slot);
    else
        show(&next, true, "%s slot %u failed", menu.pending == PENDING_LOAD ? "Load" : "Save",
                next.request_slot);
    update(&next);
}

void p4_nano_menu_status(void)
{
    if (menu.open)
        ESP_LOGI(TAG, "Menu open, item=%s slot=%u", names[menu.item], menu.slot);
}

void p4_nano_menu_set_redraw(void (*function)(void))
{
    redraw = function;
}

uint32_t p4_nano_menu_version(void)
{
    return __atomic_load_n(&version, __ATOMIC_RELAXED);
}

static void append(char *text, enum p4_nano_menu_style *style, int *length, const char *add,
        enum p4_nano_menu_style kind)
{
    for (; *add && *length < P4_NANO_MENU_CHARS; add++, (*length)++)
    {
        text[*length] = *add;
        style[*length] = kind;
    }
}

int p4_nano_menu_line(char text[P4_NANO_MENU_CHARS],
        enum p4_nano_menu_style style[P4_NANO_MENU_CHARS])
{
    struct menu shown;
    int length = 0;

    portENTER_CRITICAL(&lock);
    shown = menu;
    portEXIT_CRITICAL(&lock);
    if (!shown.open)
        return 0;
    /* MENU [Resume]  Slot 3   Save   Load   Reset */
    append(text, style, &length, "MENU ", P4_NANO_MENU_LABEL);
    if (shown.message[0])
    {
        append(text, style, &length, " ", P4_NANO_MENU_LABEL);
        append(text, style, &length, shown.message,
                shown.failed ? P4_NANO_MENU_FAILED : P4_NANO_MENU_MESSAGE);
        return length;
    }
    for (int i = 0; i < ITEMS; i++)
    {
        char name[8];
        bool selected = i == (int)shown.item;
        enum p4_nano_menu_style kind = selected ? P4_NANO_MENU_SELECTED : P4_NANO_MENU_ITEM;

        if (i == ITEM_SLOT)
            snprintf(name, sizeof(name), "Slot %u", shown.slot);
        else
            snprintf(name, sizeof(name), "%s", names[i]);
        append(text, style, &length, selected ? "[" : " ", kind);
        append(text, style, &length, name, kind);
        append(text, style, &length, selected ? "] " : "  ", kind);
    }
    return length;
}
