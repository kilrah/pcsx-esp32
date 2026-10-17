/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pcsx_control.h"
#include "pcsx_profile.h"

static bool running = true, quiet, state_busy, last_load, last_keep;
static unsigned stops, resumes, state_requests, resets, last_slot, redraws;
static char last_log[128];
/* Tickets given out, and the finished requests with their results. */
static uint32_t tickets, previous;
static struct
{
    uint32_t ticket;
    esp_err_t result;
} done[16];
static unsigned done_count;
/* The frontend finishes the previous request and frees the queue inside the
   next request call. */
static bool finish_previous_on_queue;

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
    if (finish_previous_on_queue)
    {
        finish_previous_on_queue = false;
        complete(previous, ESP_OK);
        state_busy = false;
    }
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

bool pcsx_profile_quiet(void)
{
    return quiet;
}

void mock_log(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vsnprintf(last_log, sizeof(last_log), format, args);
    va_end(args);
}

#include "p4_nano_menu.c"

static void redraw_count(void)
{
    redraws++;
}

/* The menu line as text; the selected text, if any, goes to selected. */
static const char *line(char *selected)
{
    static char text[P4_NANO_MENU_CHARS + 1];
    enum p4_nano_menu_style style[P4_NANO_MENU_CHARS];
    int length = p4_nano_menu_line(text, style), n = 0;

    text[length] = '\0';
    for (int i = 0; selected && i < length; i++)
        if (style[i] == P4_NANO_MENU_SELECTED || style[i] == P4_NANO_MENU_FAILED)
            selected[n++] = text[i];
    if (selected)
        selected[n] = '\0';
    return text;
}

/* Press and release; the release goes to the game once the press closed
   the menu. */
static void press(uint16_t buttons)
{
    assert(p4_nano_menu_input(buttons));
    p4_nano_menu_input(0);
}

static void select_item(const char *name)
{
    char selected[P4_NANO_MENU_CHARS + 1];

    for (int i = 0; i < ITEMS; i++)
    {
        line(selected);
        if (strstr(selected, name))
            return;
        press(PCSX_SERIAL_RIGHT);
    }
    assert(!"item not found");
}

int main(void)
{
    char selected[P4_NANO_MENU_CHARS + 1];

    p4_nano_menu_set_redraw(redraw_count);

    /* Closed: no line, buttons stay with the game. */
    assert(!p4_nano_menu_input(PCSX_SERIAL_START) && !*line(NULL));
    last_log[0] = '\0';
    p4_nano_menu_status();
    assert(!last_log[0]);

    /* Not inside a measured range. */
    quiet = true;
    assert(!p4_nano_menu_toggle(0) && !stops && !redraws);
    quiet = false;

    /* Opening stops the game; buttons held then are not presses. */
    assert(p4_nano_menu_toggle(PCSX_SERIAL_RIGHT) && !running && redraws == 1);
    assert(!strcmp(line(selected), "MENU [Resume]  Slot 0   Save   Load   Reset  "));
    assert(!strcmp(selected, "[Resume] "));
    assert(p4_nano_menu_input(PCSX_SERIAL_RIGHT) && redraws == 1);
    p4_nano_menu_status();
    assert(!strcmp(last_log, "Menu open, item=Resume slot=0"));

    /* LEFT and RIGHT wrap; holding does not repeat; UP and DOWN wrap the slot. */
    assert(p4_nano_menu_input(PCSX_SERIAL_RIGHT | PCSX_SERIAL_UP));
    line(selected);
    assert(!strcmp(selected, "[Resume] ") && strstr(line(NULL), "Slot 1"));
    press(PCSX_SERIAL_LEFT);
    assert(!strcmp(line(selected), "MENU  Resume   Slot 1   Save   Load  [Reset] "));
    press(PCSX_SERIAL_RIGHT);
    press(PCSX_SERIAL_DOWN);
    press(PCSX_SERIAL_DOWN);
    assert(strstr(line(selected), "Slot 9") && !strcmp(selected, "[Resume] "));
    press(PCSX_SERIAL_UP);
    press(PCSX_SERIAL_UP);
    press(PCSX_SERIAL_UP);
    p4_nano_menu_status();
    assert(!strcmp(last_log, "Menu open, item=Resume slot=2"));

    /* Slot: confirm also steps the slot. */
    select_item("Slot");
    press(PCSX_SERIAL_B);
    assert(strstr(line(selected), "[Slot 3]"));

    /* Save stays open and shows the result; a held CROSS does not repeat. */
    select_item("Save");
    assert(p4_nano_menu_input(PCSX_SERIAL_B));
    assert(state_requests == 1 && !last_load && last_slot == 3 && last_keep);
    assert(!strcmp(line(NULL), "MENU  Saving slot 3...") && p4_nano_menu_pending());
    p4_nano_menu_poll();
    assert(p4_nano_menu_pending());
    assert(p4_nano_menu_input(PCSX_SERIAL_B | PCSX_SERIAL_START) && state_requests == 1);
    /* UP while waiting: the result names the requested slot. */
    assert(p4_nano_menu_input(PCSX_SERIAL_B | PCSX_SERIAL_START | PCSX_SERIAL_UP));
    complete(tickets, ESP_OK);
    p4_nano_menu_poll();
    assert(!p4_nano_menu_pending() && !strcmp(line(NULL), "MENU  Saved slot 3") && !running);
    assert(p4_nano_menu_input(PCSX_SERIAL_B) && state_requests == 1);
    press(PCSX_SERIAL_DOWN);
    press(PCSX_SERIAL_RIGHT);
    assert(strstr(line(selected), "Slot 3") && !strcmp(selected, "[Load] "));

    /* A failed save stays open with the error; a busy queue says so. */
    press(PCSX_SERIAL_LEFT);
    press(PCSX_SERIAL_START);
    complete(tickets, -1);
    p4_nano_menu_poll();
    assert(!strcmp(line(selected), "MENU  Save slot 3 failed") && !strcmp(selected, "Save slot 3 failed"));
    state_busy = true;
    press(PCSX_SERIAL_B);
    assert(!strcmp(line(NULL), "MENU  Save busy") && state_requests == 2);
    state_busy = false;

    /* A failed load stays open; a load that works closes and resumes. */
    select_item("Load");
    press(PCSX_SERIAL_B);
    assert(state_requests == 3 && last_load && last_slot == 3);
    complete(tickets, -1);
    p4_nano_menu_poll();
    assert(!strcmp(line(NULL), "MENU  Load slot 3 failed") && !running);
    press(PCSX_SERIAL_B);
    complete(tickets, ESP_OK);
    p4_nano_menu_poll();
    assert(!*line(NULL) && running && !p4_nano_menu_input(PCSX_SERIAL_B));

    /* Only the menu's own request counts. A console request that finishes
       and frees the queue as the menu queues its load is not the load. */
    assert(p4_nano_menu_toggle(0));
    select_item("Load");
    previous = ++tickets;
    state_busy = true;
    finish_previous_on_queue = true;
    press(PCSX_SERIAL_B);
    assert(p4_nano_menu_pending() && done_count && done[done_count - 1].ticket == previous);
    p4_nano_menu_poll();
    assert(p4_nano_menu_pending() && !running);
    complete(tickets, ESP_OK);
    p4_nano_menu_poll();
    assert(!*line(NULL) && running);
    /* A failed menu load stays failed when a console save finishes after it. */
    assert(p4_nano_menu_toggle(0));
    select_item("Load");
    press(PCSX_SERIAL_B);
    complete(tickets, -1);
    complete(pcsx_control_request_state(false, 9, false), ESP_OK);
    p4_nano_menu_poll();
    assert(!strcmp(line(NULL), "MENU  Load slot 3 failed") && !running);
    press(PCSX_SERIAL_A);
    assert(!*line(NULL) && running);

    /* The slot stays for the next opening; Resume resumes. */
    assert(p4_nano_menu_toggle(0) && !running && strstr(line(selected), "Slot 3"));
    assert(!strcmp(selected, "[Resume] "));
    press(PCSX_SERIAL_B);
    assert(!*line(NULL) && running);

    /* Reset queues the reset, closes and resumes. */
    assert(p4_nano_menu_toggle(0));
    select_item("Reset");
    press(PCSX_SERIAL_B);
    assert(resets == 1 && !*line(NULL) && running);

    /* CIRCLE and HOME restore the state from before: stopped stays stopped. */
    pcsx_control_set_running(false);
    assert(p4_nano_menu_toggle(0));
    press(PCSX_SERIAL_A);
    assert(!*line(NULL) && !running);
    pcsx_control_set_running(true);
    assert(p4_nano_menu_toggle(0) && !running);
    assert(p4_nano_menu_toggle(0) && running && !*line(NULL));

    /* A console resume closes the menu without changing the game state. */
    assert(p4_nano_menu_toggle(0));
    unsigned before = resumes + stops;
    p4_nano_menu_close();
    assert(!*line(NULL) && resumes + stops == before);
    p4_nano_menu_close();
    puts("menu OK");
    return 0;
}
