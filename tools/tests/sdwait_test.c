/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* p4_nano_sd_ready(), p4_nano_sd_command() and wait_for_card() as cut out of
   boards/p4_nano/p4_nano_board.c by test_sdread.py: the LCD's second line and
   the mounts for each order of mount errors, also with a retry asked for
   during an attempt. */

#include <assert.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "p4_nano_sdmount.h"

#define TAG "test"
#define ESP_LOGI log_line
#define ESP_LOGW log_line
#define portMAX_DELAY 0xffffffffu

static void log_line(const char *tag, const char *format, ...)
{
    (void)tag;
    (void)format;
}

static struct
{
    struct { const char *name; } cid;
    struct { unsigned capacity, sector_size; } csd;
} card_data, *card = &card_data;
static atomic_bool sd_ready;
static atomic_int sd_error;
static int retry_token, *sd_retry = &retry_token;

/* The script: console requests before each wait, mount results, and a
   request during an attempt */
static int requests, results[4], result_count, mounts, during;
static bool pending;
static char second_line[32];
static jmp_buf blocked;

void p4_nano_sd_command(const char *args);

static int xSemaphoreGive(int *semaphore)
{
    (void)semaphore;
    pending = true;
    return 1;
}

/* With nothing given and no request left, the main task would wait for good. */
static int xSemaphoreTake(int *semaphore, unsigned ticks)
{
    (void)semaphore;
    (void)ticks;
    if (requests)
    {
        requests--;
        p4_nano_sd_command("retry");
    }
    if (!pending)
        longjmp(blocked, 1);
    pending = false;
    return 1;
}

static void show_message(const char *first, const char *second)
{
    (void)first;
    snprintf(second_line, sizeof(second_line), "%s", second);
}

static esp_err_t sd_start(void)
{
    esp_err_t result = results[mounts++];

    assert(mounts <= result_count);
    if (during && !--during)
        p4_nano_sd_command("retry");
    atomic_store(&sd_error, result);
    if (result == ESP_OK)
        atomic_store(&sd_ready, true);
    return result;
}

#include "sdwait_board.c"

/* Boots with the error, then runs the main task's wait */
static void run(esp_err_t boot, int asked, const esp_err_t *script, int count, int when)
{
    atomic_store(&sd_ready, false);
    atomic_store(&sd_error, boot);
    requests = asked;
    if (count)
        memcpy(results, script, count * sizeof(*script));
    result_count = count;
    mounts = 0;
    during = when;
    pending = false;
    second_line[0] = '\0';
    if (!setjmp(blocked))
        wait_for_card();
}

int main(void)
{
    /* No memory at boot: no mount, a restart asked for */
    run(ESP_ERR_NO_MEM, 1, NULL, 0, 0);
    assert(!mounts && !strcmp(second_line, "Restart the board"));
    /* A card init failure: retry offered */
    run(ESP_ERR_TIMEOUT, 0, NULL, 0, 0);
    assert(!mounts && !strcmp(second_line, "Console: sd retry"));
    /* The retry ends without memory, with another retry asked for during it:
       one mount, and the LCD asks for a restart. */
    run(ESP_ERR_TIMEOUT, 1, (const esp_err_t[]){ESP_ERR_NO_MEM}, 1, 1);
    assert(mounts == 1 && !strcmp(second_line, "Restart the board"));
    /* A failed FAT mount can be retried; the next retry mounts. */
    run(ESP_ERR_TIMEOUT, 2, (const esp_err_t[]){ESP_FAIL, ESP_OK}, 2, 0);
    assert(mounts == 2 && atomic_load(&sd_ready) && !strcmp(second_line, "Console: sd retry"));
    printf("PASS sd wait\n");
    return 0;
}
